#include "vsl/bind/layout.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace vsl::bind {

namespace {

size_t shadow_slot_size(FieldKind kind) noexcept {
    switch (kind) {
        case FieldKind::Bool: return sizeof(u8);
        case FieldKind::I32: return sizeof(i32);
        case FieldKind::I64: return sizeof(i64);
        case FieldKind::U32: return sizeof(u32);
        case FieldKind::U64: return sizeof(u64);
        case FieldKind::F32: return sizeof(float);
        case FieldKind::F64: return sizeof(double);
        case FieldKind::String:
        case FieldKind::Bytes:
        case FieldKind::Custom:
            return sizeof(ShadowDigest);
    }
    return 0;
}

size_t shadow_slot_align(FieldKind kind) noexcept {
    switch (kind) {
        case FieldKind::Bool: return alignof(u8);
        case FieldKind::I32:
        case FieldKind::U32:
        case FieldKind::F32:
            return 4u;
        case FieldKind::I64:
        case FieldKind::U64:
        case FieldKind::F64:
            return 8u;
        case FieldKind::String:
        case FieldKind::Bytes:
        case FieldKind::Custom:
            return alignof(ShadowDigest);
    }
    return 1u;
}

size_t align_up(size_t offset, size_t align) noexcept {
    if (align <= 1u) return offset;
    return (offset + align - 1u) & ~(align - 1u);
}

std::string join_path(std::string_view prefix, std::string_view sub) {
    if (prefix.empty()) return std::string(sub);
    if (sub.empty()) return std::string(prefix);
    std::string out;
    out.reserve(prefix.size() + 1u + sub.size());
    out.append(prefix);
    out.push_back('.');
    out.append(sub);
    return out;
}

template <class T>
T load_unaligned(const void* ptr) noexcept {
    T v{};
    std::memcpy(&v, ptr, sizeof(T));
    return v;
}

template <class T>
void store_unaligned(void* ptr, T v) noexcept {
    std::memcpy(ptr, &v, sizeof(T));
}

bool to_bool(const Value& v, bool& out) noexcept {
    if (const auto* b = std::get_if<bool>(&v)) {
        out = *b;
        return true;
    }
    if (const auto* i = std::get_if<i64>(&v)) {
        out = (*i != 0);
        return true;
    }
    if (const auto* u = std::get_if<u64>(&v)) {
        out = (*u != 0);
        return true;
    }
    return false;
}

bool to_i64(const Value& v, i64& out) noexcept {
    if (const auto* i = std::get_if<i64>(&v)) {
        out = *i;
        return true;
    }
    if (const auto* u = std::get_if<u64>(&v)) {
        if (*u > static_cast<u64>(std::numeric_limits<i64>::max())) return false;
        out = static_cast<i64>(*u);
        return true;
    }
    if (const auto* b = std::get_if<bool>(&v)) {
        out = *b ? 1 : 0;
        return true;
    }
    if (const auto* d = std::get_if<double>(&v)) {
        if (!std::isfinite(*d)) return false;
        out = static_cast<i64>(*d);
        return true;
    }
    return false;
}

bool to_u64(const Value& v, u64& out) noexcept {
    if (const auto* u = std::get_if<u64>(&v)) {
        out = *u;
        return true;
    }
    if (const auto* i = std::get_if<i64>(&v)) {
        if (*i < 0) return false;
        out = static_cast<u64>(*i);
        return true;
    }
    if (const auto* b = std::get_if<bool>(&v)) {
        out = *b ? 1u : 0u;
        return true;
    }
    if (const auto* d = std::get_if<double>(&v)) {
        if (!std::isfinite(*d) || *d < 0.0) return false;
        out = static_cast<u64>(*d);
        return true;
    }
    return false;
}

bool to_double(const Value& v, double& out) noexcept {
    if (const auto* d = std::get_if<double>(&v)) {
        out = *d;
        return true;
    }
    if (const auto* i = std::get_if<i64>(&v)) {
        out = static_cast<double>(*i);
        return true;
    }
    if (const auto* u = std::get_if<u64>(&v)) {
        out = static_cast<double>(*u);
        return true;
    }
    return false;
}

}  // namespace

void* SubObjectSpan::resolve(void* root) const {
    void* cur = root;
    for (const auto& step : ptr_chain) {
        if (!cur) return nullptr;
        cur = step(cur);
    }
    return cur;
}

const void* SubObjectSpan::resolve_const(const void* root) const {
    return resolve(const_cast<void*>(root));
}

void* FieldBinding::resolve_owner(void* root) const {
    void* cur = root;
    for (const auto& step : ptr_chain) {
        if (!cur) return nullptr;
        cur = step(cur);
    }
    return cur;
}

const void* FieldBinding::resolve_owner_const(const void* root) const {
    return resolve_owner(const_cast<void*>(root));
}

Value FieldBinding::read_value_from_owner(const void* owner) const {
    if (!owner) return Value{};
    if (kind == FieldKind::Custom) {
        if (!codec.read) return Value{};
        return codec.read(owner);
    }
    const auto* addr = static_cast<const u8*>(owner) + byte_offset;
    switch (kind) {
        case FieldKind::Bool:
            return Value{load_unaligned<bool>(addr)};
        case FieldKind::I32:
            return Value{static_cast<i64>(load_unaligned<i32>(addr))};
        case FieldKind::I64:
            return Value{load_unaligned<i64>(addr)};
        case FieldKind::U32:
            return Value{static_cast<u64>(load_unaligned<u32>(addr))};
        case FieldKind::U64:
            return Value{load_unaligned<u64>(addr)};
        case FieldKind::F32:
            return Value{static_cast<double>(load_unaligned<float>(addr))};
        case FieldKind::F64:
            return Value{load_unaligned<double>(addr)};
        case FieldKind::String: {
            const auto* s = reinterpret_cast<const std::string*>(addr);
            return Value{*s};
        }
        case FieldKind::Bytes: {
            const auto* b = reinterpret_cast<const std::vector<u8>*>(addr);
            return Value{*b};
        }
        case FieldKind::Custom:
            return Value{};
    }
    return Value{};
}

Value FieldBinding::read_value(const void* root) const {
    return read_value_from_owner(resolve_owner_const(root));
}

bool FieldBinding::write_value_to_owner(void* owner, const Value& value) const {
    if (!owner) return false;
    if (kind == FieldKind::Custom) {
        if (!codec.write) return false;
        return codec.write(owner, value);
    }
    auto* addr = static_cast<u8*>(owner) + byte_offset;
    switch (kind) {
        case FieldKind::Bool: {
            bool b = false;
            if (!to_bool(value, b)) return false;
            store_unaligned<bool>(addr, b);
            return true;
        }
        case FieldKind::I32: {
            i64 v = 0;
            if (!to_i64(value, v)) return false;
            if (v < std::numeric_limits<i32>::min() || v > std::numeric_limits<i32>::max()) return false;
            store_unaligned<i32>(addr, static_cast<i32>(v));
            return true;
        }
        case FieldKind::I64: {
            i64 v = 0;
            if (!to_i64(value, v)) return false;
            store_unaligned<i64>(addr, v);
            return true;
        }
        case FieldKind::U32: {
            u64 v = 0;
            if (!to_u64(value, v) || v > std::numeric_limits<u32>::max()) return false;
            store_unaligned<u32>(addr, static_cast<u32>(v));
            return true;
        }
        case FieldKind::U64: {
            u64 v = 0;
            if (!to_u64(value, v)) return false;
            store_unaligned<u64>(addr, v);
            return true;
        }
        case FieldKind::F32: {
            double d = 0.0;
            if (!to_double(value, d)) return false;
            store_unaligned<float>(addr, static_cast<float>(d));
            return true;
        }
        case FieldKind::F64: {
            double d = 0.0;
            if (!to_double(value, d)) return false;
            store_unaligned<double>(addr, d);
            return true;
        }
        case FieldKind::String: {
            const auto* s = std::get_if<std::string>(&value);
            if (!s) return false;
            *reinterpret_cast<std::string*>(addr) = *s;
            return true;
        }
        case FieldKind::Bytes: {
            if (const auto* b = std::get_if<std::vector<u8>>(&value)) {
                *reinterpret_cast<std::vector<u8>*>(addr) = *b;
                return true;
            }
            if (const auto* s = std::get_if<std::string>(&value)) {
                auto* dst = reinterpret_cast<std::vector<u8>*>(addr);
                dst->assign(reinterpret_cast<const u8*>(s->data()),
                            reinterpret_cast<const u8*>(s->data()) + s->size());
                return true;
            }
            return false;
        }
        case FieldKind::Custom:
            return false;
    }
    return false;
}

bool FieldBinding::write_value(void* root, const Value& value) const {
    return write_value_to_owner(resolve_owner(root), value);
}

ShadowDigest FieldBinding::read_digest_from_owner(const void* owner) const {
    ShadowDigest d{};
    if (!owner) return d;
    if (kind == FieldKind::Custom) {
        if (codec.digest) {
            d = codec.digest(owner);
            d.initialized = true;
            return d;
        }
        if (codec.read) {
            Value v = codec.read(owner);
            if (const auto* s = std::get_if<std::string>(&v)) {
                d.size = s->size();
                d.hash = xxh3_64(s->data(), s->size(), 0x56534C4355535431ull);
                d.initialized = true;
            } else if (const auto* b = std::get_if<std::vector<u8>>(&v)) {
                d.size = b->size();
                d.hash = xxh3_64(b->data(), b->size(), 0x56534C4355535432ull);
                d.initialized = true;
            } else if (const auto* i = std::get_if<i64>(&v)) {
                d.size = sizeof(i64);
                d.hash = xxh3_64(i, sizeof(i64), 0x56534C4355535433ull);
                d.initialized = true;
            } else if (const auto* u = std::get_if<u64>(&v)) {
                d.size = sizeof(u64);
                d.hash = xxh3_64(u, sizeof(u64), 0x56534C4355535434ull);
                d.initialized = true;
            } else if (const auto* dbl = std::get_if<double>(&v)) {
                d.size = sizeof(double);
                d.hash = xxh3_64(dbl, sizeof(double), 0x56534C4355535435ull);
                d.initialized = true;
            } else if (const auto* bl = std::get_if<bool>(&v)) {
                u8 byte = *bl ? 1u : 0u;
                d.size = 1u;
                d.hash = xxh3_64(&byte, 1u, 0x56534C4355535436ull);
                d.initialized = true;
            }
        }
        return d;
    }
    const auto* addr = static_cast<const u8*>(owner) + byte_offset;
    if (kind == FieldKind::String) {
        const auto* s = reinterpret_cast<const std::string*>(addr);
        d.size = s->size();
        d.hash = xxh3_64(s->data(), s->size(), 0x56534C535452494Eull);
        d.initialized = true;
        return d;
    }
    if (kind == FieldKind::Bytes) {
        const auto* b = reinterpret_cast<const std::vector<u8>*>(addr);
        d.size = b->size();
        d.hash = xxh3_64(b->data(), b->size(), 0x56534C4259544553ull);
        d.initialized = true;
        return d;
    }
    return d;
}

ShadowDigest FieldBinding::read_digest(const void* root) const {
    return read_digest_from_owner(resolve_owner_const(root));
}

u32 TypeLayout::find_by_path(std::string_view path) const noexcept {
    auto it = path_index_.find(std::string(path));
    return it == path_index_.end() ? kInvalidFieldIndex : it->second;
}

u32 TypeLayout::find_by_id(FieldId id) const noexcept {
    auto it = id_index_.find(id);
    return it == id_index_.end() ? kInvalidFieldIndex : it->second;
}

std::vector<u32> TypeLayout::fields_under_prefix(std::string_view prefix) const {
    std::vector<u32> out;
    if (prefix.empty()) return out;
    for (const auto& f : fields_) {
        if (f.path == prefix ||
            (f.path.size() > prefix.size() &&
             f.path.compare(0, prefix.size(), prefix) == 0 &&
             f.path[prefix.size()] == '.')) {
            out.push_back(f.index);
        }
    }
    return out;
}

TypeLayoutBuilder::TypeLayoutBuilder(std::string name) : name_(std::move(name)) {}

TypeLayoutBuilder& TypeLayoutBuilder::add_primitive(std::string path,
                                                    FieldKind kind,
                                                    size_t offset,
                                                    FieldOptions opts) {
    FieldBinding fb;
    fb.path = std::move(path);
    fb.id = make_field_id(fb.path);
    fb.kind = kind;
    fb.byte_offset = offset;
    fb.direction = opts.direction;
    fb.interest = opts.interest;
    fb.compare = opts.compare;
    fb.epsilon = opts.epsilon;
    fb.flags = opts.flags;
    fields_.push_back(std::move(fb));
    return *this;
}

TypeLayoutBuilder& TypeLayoutBuilder::add_bool(std::string path, size_t offset, FieldOptions opts) {
    return add_primitive(std::move(path), FieldKind::Bool, offset, opts);
}

TypeLayoutBuilder& TypeLayoutBuilder::add_i32(std::string path, size_t offset, FieldOptions opts) {
    return add_primitive(std::move(path), FieldKind::I32, offset, opts);
}

TypeLayoutBuilder& TypeLayoutBuilder::add_i64(std::string path, size_t offset, FieldOptions opts) {
    return add_primitive(std::move(path), FieldKind::I64, offset, opts);
}

TypeLayoutBuilder& TypeLayoutBuilder::add_u32(std::string path, size_t offset, FieldOptions opts) {
    return add_primitive(std::move(path), FieldKind::U32, offset, opts);
}

TypeLayoutBuilder& TypeLayoutBuilder::add_u64(std::string path, size_t offset, FieldOptions opts) {
    return add_primitive(std::move(path), FieldKind::U64, offset, opts);
}

TypeLayoutBuilder& TypeLayoutBuilder::add_f32(std::string path, size_t offset, FieldOptions opts) {
    return add_primitive(std::move(path), FieldKind::F32, offset, opts);
}

TypeLayoutBuilder& TypeLayoutBuilder::add_f64(std::string path, size_t offset, FieldOptions opts) {
    return add_primitive(std::move(path), FieldKind::F64, offset, opts);
}

TypeLayoutBuilder& TypeLayoutBuilder::add_string(std::string path, size_t offset, FieldOptions opts) {
    return add_primitive(std::move(path), FieldKind::String, offset, opts);
}

TypeLayoutBuilder& TypeLayoutBuilder::add_bytes(std::string path, size_t offset, FieldOptions opts) {
    return add_primitive(std::move(path), FieldKind::Bytes, offset, opts);
}

TypeLayoutBuilder& TypeLayoutBuilder::add_custom(std::string path, FieldCodec codec, FieldOptions opts) {
    FieldBinding fb;
    fb.path = std::move(path);
    fb.id = make_field_id(fb.path);
    fb.kind = FieldKind::Custom;
    fb.direction = opts.direction;
    fb.interest = opts.interest;
    fb.compare = opts.compare;
    fb.epsilon = opts.epsilon;
    fb.flags = opts.flags;
    fb.codec = std::move(codec);
    fields_.push_back(std::move(fb));
    return *this;
}

TypeLayoutBuilder& TypeLayoutBuilder::add_nested(std::string prefix,
                                                 size_t member_offset,
                                                 const TypeLayout& sub_layout,
                                                 FieldOptions override_opts,
                                                 bool inherit_sub_options) {
    const u32 base_field = static_cast<u32>(fields_.size());
    const u32 base_span = static_cast<u32>(spans_.size());

    for (const auto& sub_span : sub_layout.spans()) {
        SubObjectSpan sp;
        sp.prefix = join_path(prefix, sub_span.prefix);
        sp.ptr_chain.reserve(sub_span.ptr_chain.size() + 1u);
        sp.ptr_chain.push_back([member_offset](void* root) -> void* {
            if (!root) return nullptr;
            return static_cast<u8*>(root) + member_offset;
        });
        for (const auto& step : sub_span.ptr_chain) sp.ptr_chain.push_back(step);
        sp.version_fn = sub_span.version_fn;
        sp.begin_field = base_field + sub_span.begin_field;
        sp.end_field = base_field + sub_span.end_field;
        spans_.push_back(std::move(sp));
    }

    for (const auto& sf : sub_layout.fields()) {
        FieldBinding fb = sf;
        fb.path = join_path(prefix, sf.path);
        fb.id = make_field_id(fb.path);
        if (sf.ptr_chain.empty()) {
            fb.byte_offset = member_offset + sf.byte_offset;
            if (sf.kind == FieldKind::Custom) {
                FieldCodec wrapped;
                if (sf.codec.read) {
                    wrapped.read = [fn = sf.codec.read, member_offset](const void* root) -> Value {
                        if (!root) return Value{};
                        return fn(static_cast<const u8*>(root) + member_offset);
                    };
                }
                if (sf.codec.write) {
                    wrapped.write = [fn = sf.codec.write, member_offset](void* root, const Value& v) -> bool {
                        if (!root) return false;
                        return fn(static_cast<u8*>(root) + member_offset, v);
                    };
                }
                if (sf.codec.digest) {
                    wrapped.digest = [fn = sf.codec.digest, member_offset](const void* root) -> ShadowDigest {
                        if (!root) return ShadowDigest{};
                        return fn(static_cast<const u8*>(root) + member_offset);
                    };
                }
                fb.codec = std::move(wrapped);
            }
        } else {
            fb.ptr_chain.clear();
            fb.ptr_chain.reserve(sf.ptr_chain.size() + 1u);
            fb.ptr_chain.push_back([member_offset](void* root) -> void* {
                if (!root) return nullptr;
                return static_cast<u8*>(root) + member_offset;
            });
            for (const auto& step : sf.ptr_chain) fb.ptr_chain.push_back(step);
            if (sf.span_index != kInvalidFieldIndex) {
                fb.span_index = base_span + sf.span_index;
            }
        }

        if (inherit_sub_options) {
            fb.direction = sf.direction & override_opts.direction;
            fb.interest = sf.interest & override_opts.interest;
            fb.flags = sf.flags | override_opts.flags;
        } else {
            fb.direction = override_opts.direction;
            fb.interest = override_opts.interest;
            fb.compare = override_opts.compare;
            fb.epsilon = override_opts.epsilon;
            fb.flags = override_opts.flags;
        }
        fields_.push_back(std::move(fb));
    }
    return *this;
}

TypeLayoutBuilder& TypeLayoutBuilder::add_nested_ptr(std::string prefix,
                                                     PtrResolverFn resolver,
                                                     const TypeLayout& sub_layout,
                                                     FieldOptions override_opts,
                                                     bool inherit_sub_options,
                                                     VersionFn version_fn) {
    const u32 begin_field = static_cast<u32>(fields_.size());
    const u32 end_field = begin_field + static_cast<u32>(sub_layout.field_count());
    const u32 outer_span_idx = static_cast<u32>(spans_.size());

    SubObjectSpan outer_span;
    outer_span.prefix = prefix;
    outer_span.ptr_chain.push_back(resolver);
    outer_span.version_fn = std::move(version_fn);
    outer_span.begin_field = begin_field;
    outer_span.end_field = end_field;
    spans_.push_back(std::move(outer_span));

    const u32 sub_span_base = static_cast<u32>(spans_.size());
    for (const auto& sub_span : sub_layout.spans()) {
        SubObjectSpan sp;
        sp.prefix = join_path(prefix, sub_span.prefix);
        sp.ptr_chain.reserve(sub_span.ptr_chain.size() + 1u);
        sp.ptr_chain.push_back(resolver);
        for (const auto& step : sub_span.ptr_chain) sp.ptr_chain.push_back(step);
        sp.version_fn = sub_span.version_fn;
        sp.begin_field = begin_field + sub_span.begin_field;
        sp.end_field = begin_field + sub_span.end_field;
        spans_.push_back(std::move(sp));
    }

    for (const auto& sf : sub_layout.fields()) {
        FieldBinding fb = sf;
        fb.path = join_path(prefix, sf.path);
        fb.id = make_field_id(fb.path);
        fb.ptr_chain.clear();
        fb.ptr_chain.reserve(sf.ptr_chain.size() + 1u);
        fb.ptr_chain.push_back(resolver);
        for (const auto& step : sf.ptr_chain) fb.ptr_chain.push_back(step);

        if (sf.span_index != kInvalidFieldIndex) {
            fb.span_index = sub_span_base + sf.span_index;
        } else {
            fb.span_index = outer_span_idx;
        }

        if (inherit_sub_options) {
            fb.direction = sf.direction & override_opts.direction;
            fb.interest = sf.interest & override_opts.interest;
            fb.flags = sf.flags | override_opts.flags;
        } else {
            fb.direction = override_opts.direction;
            fb.interest = override_opts.interest;
            fb.compare = override_opts.compare;
            fb.epsilon = override_opts.epsilon;
            fb.flags = override_opts.flags;
        }
        fields_.push_back(std::move(fb));
    }
    return *this;
}

SharedTypeLayout TypeLayoutBuilder::build() {
    auto layout = std::make_shared<TypeLayout>();
    layout->name_ = name_;
    layout->id_ = make_type_id(name_);
    layout->fields_ = std::move(fields_);
    layout->spans_ = std::move(spans_);

    size_t shadow_cursor = 0;
    for (u32 i = 0; i < static_cast<u32>(layout->fields_.size()); ++i) {
        FieldBinding& fb = layout->fields_[i];
        if (fb.path.empty()) {
            throw std::invalid_argument("vsl::bind: field path must not be empty");
        }
        fb.index = i;
        fb.id = make_field_id(fb.path);
        if (layout->path_index_.contains(fb.path)) {
            throw std::invalid_argument("vsl::bind: duplicate field path: " + fb.path);
        }
        if (layout->id_index_.contains(fb.id)) {
            throw std::invalid_argument("vsl::bind: field id hash collision: " + fb.path);
        }

        if (has_direction(fb.direction, SyncDirection::MemoryToVsl)) {
            const size_t align = shadow_slot_align(fb.kind);
            const size_t sz = shadow_slot_size(fb.kind);
            shadow_cursor = align_up(shadow_cursor, align);
            fb.pull_index = static_cast<u32>(layout->pull_fields_.size());
            fb.shadow_offset = shadow_cursor;
            fb.shadow_size = sz;
            shadow_cursor += sz;
            layout->pull_fields_.push_back(i);
        } else {
            fb.pull_index = kInvalidFieldIndex;
            fb.shadow_offset = 0;
            fb.shadow_size = 0;
        }

        if (has_direction(fb.direction, SyncDirection::VslToMemory)) {
            fb.push_index = static_cast<u32>(layout->push_fields_.size());
            layout->push_fields_.push_back(i);
        } else {
            fb.push_index = kInvalidFieldIndex;
        }

        layout->path_index_.emplace(fb.path, i);
        layout->id_index_.emplace(fb.id, i);
    }
    layout->shadow_bytes_ = shadow_cursor == 0 ? 0 : align_up(shadow_cursor, alignof(ShadowDigest));
    return layout;
}

u32 ColumnLayout::find_by_path(std::string_view path) const noexcept {
    auto it = path_index_.find(std::string(path));
    return it == path_index_.end() ? kInvalidFieldIndex : it->second;
}

u32 ColumnLayout::find_by_id(FieldId id) const noexcept {
    auto it = id_index_.find(id);
    return it == id_index_.end() ? kInvalidFieldIndex : it->second;
}

ColumnLayoutBuilder::ColumnLayoutBuilder(std::string name) : name_(std::move(name)) {}

ColumnLayoutBuilder& ColumnLayoutBuilder::add_column(std::string path, FieldKind kind, FieldOptions opts) {
    ColumnDesc desc;
    desc.path = std::move(path);
    desc.id = make_field_id(desc.path);
    desc.kind = kind;
    desc.direction = opts.direction;
    desc.interest = opts.interest;
    desc.compare = opts.compare;
    desc.epsilon = opts.epsilon;
    desc.flags = opts.flags;
    columns_.push_back(std::move(desc));
    return *this;
}

ColumnLayoutBuilder& ColumnLayoutBuilder::add_custom_column(std::string path, ColumnCodec codec, FieldOptions opts) {
    ColumnDesc desc;
    desc.path = std::move(path);
    desc.id = make_field_id(desc.path);
    desc.kind = FieldKind::Custom;
    desc.direction = opts.direction;
    desc.interest = opts.interest;
    desc.compare = opts.compare;
    desc.epsilon = opts.epsilon;
    desc.flags = opts.flags;
    desc.codec = std::move(codec);
    columns_.push_back(std::move(desc));
    return *this;
}

SharedColumnLayout ColumnLayoutBuilder::build() {
    auto layout = std::make_shared<ColumnLayout>();
    layout->name_ = name_;
    layout->id_ = make_type_id(name_);
    layout->columns_ = std::move(columns_);
    for (u32 i = 0; i < static_cast<u32>(layout->columns_.size()); ++i) {
        ColumnDesc& col = layout->columns_[i];
        if (col.path.empty()) {
            throw std::invalid_argument("vsl::bind: column path must not be empty");
        }
        col.index = i;
        col.id = make_field_id(col.path);
        if (layout->path_index_.contains(col.path)) {
            throw std::invalid_argument("vsl::bind: duplicate column path: " + col.path);
        }
        if (layout->id_index_.contains(col.id)) {
            throw std::invalid_argument("vsl::bind: column id hash collision: " + col.path);
        }
        if (has_direction(col.direction, SyncDirection::MemoryToVsl)) {
            col.pull_index = static_cast<u32>(layout->pull_columns_.size());
            layout->pull_columns_.push_back(i);
        }
        if (has_direction(col.direction, SyncDirection::VslToMemory)) {
            col.push_index = static_cast<u32>(layout->push_columns_.size());
            layout->push_columns_.push_back(i);
        }
        layout->path_index_.emplace(col.path, i);
        layout->id_index_.emplace(col.id, i);
    }
    return layout;
}

bool TypeRegistry::register_layout(SharedTypeLayout layout) {
    if (!layout || layout->name().empty()) return false;
    by_id_[layout->id()] = layout;
    by_name_[std::string(layout->name())] = std::move(layout);
    return true;
}

SharedTypeLayout TypeRegistry::find(TypeId id) const noexcept {
    auto it = by_id_.find(id);
    return it == by_id_.end() ? nullptr : it->second;
}

SharedTypeLayout TypeRegistry::find(std::string_view name) const noexcept {
    auto it = by_name_.find(std::string(name));
    return it == by_name_.end() ? nullptr : it->second;
}

}  // namespace vsl::bind
