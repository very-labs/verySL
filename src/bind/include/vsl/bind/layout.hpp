#pragma once

#include "vsl/bind/types.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::bind {

struct ShadowDigest {
    u64 hash = 0;
    u64 size = 0;
    bool initialized = false;
};

using PtrResolverFn = std::function<void*(void*)>;
using VersionFn = std::function<u64(const void*)>;
using CustomReadFn = std::function<Value(const void*)>;
using CustomWriteFn = std::function<bool(void*, const Value&)>;
using CustomDigestFn = std::function<ShadowDigest(const void*)>;

struct FieldCodec {
    CustomReadFn read;
    CustomWriteFn write;
    CustomDigestFn digest;
};

struct FieldOptions {
    SyncDirection direction = SyncDirection::Bidirectional;
    InterestMask interest = kInterestAll;
    ComparePolicy compare = ComparePolicy::BitExact;
    double epsilon = 1e-6;
    FieldFlags flags = FieldFlags::None;
};

struct SubObjectSpan {
    std::string prefix;
    std::vector<PtrResolverFn> ptr_chain;
    VersionFn version_fn;
    u32 begin_field = 0;
    u32 end_field = 0;

    void* resolve(void* root) const;
    const void* resolve_const(const void* root) const;
};

struct FieldBinding {
    std::string path;
    FieldId id = 0;
    u32 index = 0;
    u32 pull_index = kInvalidFieldIndex;
    u32 push_index = kInvalidFieldIndex;
    FieldKind kind = FieldKind::I64;
    size_t byte_offset = 0;
    size_t shadow_offset = 0;
    size_t shadow_size = 0;
    SyncDirection direction = SyncDirection::Bidirectional;
    InterestMask interest = kInterestAll;
    ComparePolicy compare = ComparePolicy::BitExact;
    double epsilon = 1e-6;
    FieldFlags flags = FieldFlags::None;
    u32 span_index = kInvalidFieldIndex;
    std::vector<PtrResolverFn> ptr_chain;
    FieldCodec codec;

    bool is_pod_scalar() const noexcept { return is_pod_field(kind); }
    bool can_pull() const noexcept { return pull_index != kInvalidFieldIndex; }
    bool can_push() const noexcept { return push_index != kInvalidFieldIndex; }

    void* resolve_owner(void* root) const;
    const void* resolve_owner_const(const void* root) const;
    Value read_value_from_owner(const void* owner) const;
    bool write_value_to_owner(void* owner, const Value& value) const;
    ShadowDigest read_digest_from_owner(const void* owner) const;

    Value read_value(const void* root) const;
    bool write_value(void* root, const Value& value) const;
    ShadowDigest read_digest(const void* root) const;
};

class TypeLayout {
public:
    TypeLayout() = default;

    std::string_view name() const noexcept { return name_; }
    TypeId id() const noexcept { return id_; }
    size_t field_count() const noexcept { return fields_.size(); }
    size_t pull_field_count() const noexcept { return pull_fields_.size(); }
    size_t push_field_count() const noexcept { return push_fields_.size(); }
    size_t shadow_bytes() const noexcept { return shadow_bytes_; }
    size_t span_count() const noexcept { return spans_.size(); }

    const std::vector<FieldBinding>& fields() const noexcept { return fields_; }
    const FieldBinding& field(u32 index) const { return fields_.at(index); }
    const std::vector<u32>& pull_fields() const noexcept { return pull_fields_; }
    const std::vector<u32>& push_fields() const noexcept { return push_fields_; }
    const std::vector<SubObjectSpan>& spans() const noexcept { return spans_; }
    const SubObjectSpan& span(u32 index) const { return spans_.at(index); }

    u32 find_by_path(std::string_view path) const noexcept;
    u32 find_by_id(FieldId id) const noexcept;
    std::vector<u32> fields_under_prefix(std::string_view prefix) const;

private:
    friend class TypeLayoutBuilder;

    std::string name_;
    TypeId id_ = 0;
    size_t shadow_bytes_ = 0;
    std::vector<FieldBinding> fields_;
    std::vector<u32> pull_fields_;
    std::vector<u32> push_fields_;
    std::vector<SubObjectSpan> spans_;
    std::unordered_map<std::string, u32> path_index_;
    std::unordered_map<FieldId, u32> id_index_;
};

using SharedTypeLayout = std::shared_ptr<const TypeLayout>;

class TypeLayoutBuilder {
public:
    explicit TypeLayoutBuilder(std::string name);

    TypeLayoutBuilder& add_bool(std::string path, size_t offset, FieldOptions opts = {});
    TypeLayoutBuilder& add_i32(std::string path, size_t offset, FieldOptions opts = {});
    TypeLayoutBuilder& add_i64(std::string path, size_t offset, FieldOptions opts = {});
    TypeLayoutBuilder& add_u32(std::string path, size_t offset, FieldOptions opts = {});
    TypeLayoutBuilder& add_u64(std::string path, size_t offset, FieldOptions opts = {});
    TypeLayoutBuilder& add_f32(std::string path, size_t offset, FieldOptions opts = {});
    TypeLayoutBuilder& add_f64(std::string path, size_t offset, FieldOptions opts = {});
    TypeLayoutBuilder& add_string(std::string path, size_t offset, FieldOptions opts = {});
    TypeLayoutBuilder& add_bytes(std::string path, size_t offset, FieldOptions opts = {});
    TypeLayoutBuilder& add_custom(std::string path, FieldCodec codec, FieldOptions opts = {});

    TypeLayoutBuilder& add_nested(std::string prefix,
                                  size_t member_offset,
                                  const TypeLayout& sub_layout,
                                  FieldOptions override_opts = {},
                                  bool inherit_sub_options = true);

    TypeLayoutBuilder& add_nested_ptr(std::string prefix,
                                      PtrResolverFn resolver,
                                      const TypeLayout& sub_layout,
                                      FieldOptions override_opts = {},
                                      bool inherit_sub_options = true,
                                      VersionFn version_fn = {});

    SharedTypeLayout build();

private:
    TypeLayoutBuilder& add_primitive(std::string path, FieldKind kind, size_t offset, FieldOptions opts);

    std::string name_;
    std::vector<FieldBinding> fields_;
    std::vector<SubObjectSpan> spans_;
};

struct ColumnCodec {
    std::function<Value(const void* col_data, size_t row, size_t stride)> read_row;
    std::function<bool(void* col_data, size_t row, size_t stride, const Value&)> write_row;
    std::function<ShadowDigest(const void* col_data, size_t row, size_t stride)> digest_row;
};

struct ColumnDesc {
    std::string path;
    FieldId id = 0;
    u32 index = 0;
    u32 pull_index = kInvalidFieldIndex;
    u32 push_index = kInvalidFieldIndex;
    FieldKind kind = FieldKind::F32;
    SyncDirection direction = SyncDirection::MemoryToVsl;
    InterestMask interest = kInterestAll;
    ComparePolicy compare = ComparePolicy::BitExact;
    double epsilon = 1e-6;
    FieldFlags flags = FieldFlags::None;
    ColumnCodec codec;

    bool can_pull() const noexcept { return pull_index != kInvalidFieldIndex; }
    bool can_push() const noexcept { return push_index != kInvalidFieldIndex; }
};

class ColumnLayout {
public:
    ColumnLayout() = default;

    std::string_view name() const noexcept { return name_; }
    TypeId id() const noexcept { return id_; }
    size_t column_count() const noexcept { return columns_.size(); }
    size_t pull_column_count() const noexcept { return pull_columns_.size(); }
    size_t push_column_count() const noexcept { return push_columns_.size(); }

    const std::vector<ColumnDesc>& columns() const noexcept { return columns_; }
    const ColumnDesc& column(u32 index) const { return columns_.at(index); }
    const std::vector<u32>& pull_columns() const noexcept { return pull_columns_; }
    const std::vector<u32>& push_columns() const noexcept { return push_columns_; }

    u32 find_by_path(std::string_view path) const noexcept;
    u32 find_by_id(FieldId id) const noexcept;

private:
    friend class ColumnLayoutBuilder;

    std::string name_;
    TypeId id_ = 0;
    std::vector<ColumnDesc> columns_;
    std::vector<u32> pull_columns_;
    std::vector<u32> push_columns_;
    std::unordered_map<std::string, u32> path_index_;
    std::unordered_map<FieldId, u32> id_index_;
};

using SharedColumnLayout = std::shared_ptr<const ColumnLayout>;

class ColumnLayoutBuilder {
public:
    explicit ColumnLayoutBuilder(std::string name);

    ColumnLayoutBuilder& add_column(std::string path, FieldKind kind, FieldOptions opts = {});
    ColumnLayoutBuilder& add_custom_column(std::string path, ColumnCodec codec, FieldOptions opts = {});
    SharedColumnLayout build();

private:
    std::string name_;
    std::vector<ColumnDesc> columns_;
};

class TypeRegistry {
public:
    bool register_layout(SharedTypeLayout layout);
    SharedTypeLayout find(TypeId id) const noexcept;
    SharedTypeLayout find(std::string_view name) const noexcept;
    size_t size() const noexcept { return by_id_.size(); }

private:
    std::unordered_map<TypeId, SharedTypeLayout> by_id_;
    std::unordered_map<std::string, SharedTypeLayout> by_name_;
};

}  // namespace vsl::bind
