#pragma once
#include "vsl/compose/change.hpp"
#include "vsl/wire/model_view.hpp"
#include <cstddef>
#include <map>
#include <memory>
#include <string_view>
#include <vector>

namespace vsl::compose {
using FieldId = u64;
FieldId field_id(std::string_view name);
struct FieldDescriptor {
    FieldId id;
    u32 index, entry;
    ValueKind kind;
    std::string_view name;
};
struct TypeDescriptor {
    std::string_view name;
    std::map<std::string_view, FieldDescriptor> fields;
    const FieldDescriptor& field(std::string_view name) const { return fields.at(name); }
};

// Names share a global wire dictionary. Types independently constrain each field.
class Schema {
public:
    explicit Schema(wire::ModelView);
    const auto& types() const & { return types_; }
    const auto& types() const && = delete;
    const TypeDescriptor& type(std::string_view name) const & { return types_.at(name); }
    const TypeDescriptor& type(std::string_view) const && = delete;
    u32 index(std::string_view name) const { return indices_.at(name); }
    std::string_view name(u32 index) const { return names_.at(index); }
    size_t field_count() const { return names_.size(); }
    u64 hash() const { return hash_; }
    u64 base_hash() const { return base_hash_; }
    wire::ModelView base() const { return base_; }
    Scalar value(u32 entry) const;
private:
    wire::ModelView base_;
    std::map<std::string_view, TypeDescriptor> types_;
    std::map<std::string_view, u32> indices_;
    std::vector<std::string_view> names_;
    u64 hash_ = 0, base_hash_ = 0;
};
using SharedSchema = std::shared_ptr<const Schema>;
} // namespace vsl::compose
