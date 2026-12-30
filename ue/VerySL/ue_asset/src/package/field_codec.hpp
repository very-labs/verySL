#pragma once

#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {

struct TagVisitor {
    std::function<void(u32, const TaggedProperty&, bool decoded)> tag;
    std::function<void(u32, std::string_view)> legacy_element;
    std::function<void(u32, const BootstrapProperty*)> reference{};
    std::function<void(u32, u32, std::string_view, const BootstrapProperty*)> soft_object{};
};

struct NotifyEdit {
    i32 attachment = 0;
    unsigned replacements = 0;
};

struct EditContext {
    const ExportEntry* owner = nullptr;
    const BootstrapProperty* declaration = nullptr;
    bool allow_keys = false;
    std::vector<std::string>* new_names = nullptr;
    bool restoring = false;
    bool* append_null_path = nullptr;
    bool parameter_store = false;
    const TaggedProperty* root = nullptr;
    NotifyEdit* notify = nullptr;
};

bool read_string(std::span<const u8>, size_t& pos, std::string& out);
const BootstrapProperty* property_declaration(const PackageData&, const ExportEntry&, std::string_view, i32);
std::string reflected_class_path(const PackageData&, i32);
bool matches_class_parent(const BootstrapRegistry&, std::string_view saved, std::string_view declared);
const BootstrapType* user_enum(const PackageData&, std::span<const PropertyTypeNode>, std::string_view old);
std::span<const std::string_view> archive_enumerators(const PackageData&, const ExportEntry&, const TaggedProperty& root,
                                                      std::string_view name, std::span<const PropertyTypeNode>, std::string_view old);
bool compatible_reference(const PackageData&, const BootstrapProperty*, std::string_view kind, i32 index);
int reflected_object_kind(const PackageData&, i32 index);
bool native_delegate(const PackageData&, i32 parent, std::string_view name, bool multicast);
bool blueprint_delegate(const PackageData&, i32 parent, std::string_view name, std::string_view guid, bool multicast);
size_t niagara_data_size(const PackageData&, i32 index);
bool transient_reference(const BootstrapProperty*);
struct ReferenceScope {
    const ExportEntry& object;
    const TaggedProperty* root = nullptr;
    const TaggedProperty* container = nullptr;
    std::string_view structure{};
};
bool default_reference(const PackageData&, ReferenceScope, const TaggedPropertyBlock&, std::string_view name,
                       size_t ordinal, bool restoring, const BootstrapProperty*, PropertyWriteSpec&);
bool resolver_context(const PackageData&, const ExportEntry&, const TaggedPropertyBlock&, bool omitted = false);
bool bind_hit_template(const PackageData&, const ExportEntry&, TaggedProperty&, i32 component, bool restoring);
bool valid_event_change(const PackageData&, ReferenceScope, const TaggedPropertyBlock&, std::span<const u8>, bool structural);
bool alternate_event(const PackageData&, const ExportEntry&, TaggedProperty&);
bool edit_empty_cache(const PackageData&, const BootstrapProperty*, const TaggedPropertyBlock&, std::span<const u8> raw,
                      std::string_view name, size_t ordinal, bool restoring, ReferenceScope, std::vector<u8>& result);
bool editable_layout(const TaggedProperty&);

struct ReferenceProjection {
    const std::function<std::string(i32)>& reference;
    bool failed = false;

    std::string render(i32 index) {
        auto result = reference(index);
        if (result.empty()) failed = true;
        return result;
    }
};

bool read_fields(const PackageData&, std::span<const u8>, TaggedPropertyBlock&, std::string&);
bool instanced_fields(const PackageData&, std::span<const u8>, const Model*, u32, std::string&,
                      std::vector<u8>&, int depth, ReferenceProjection* refs = nullptr, const TagVisitor* visit = nullptr,
                      EditContext = {}, std::string_view owner = {});
bool project(const PackageData&, const TaggedProperty&, int depth, std::string&, bool* has_opaque_children = nullptr);
bool project_references(const PackageData&, const TaggedProperty&, const std::function<std::string(i32)>& reference,
                        std::string& text);
bool encode_edit_value(const PackageData&, const TaggedProperty&, const Model&, u32, std::vector<u8>&,
                       std::string&, bool allow_container_changes, const TagVisitor* visit = nullptr, EditContext = {});
bool protected_struct(std::span<const PropertyTypeNode>);
void resolve_legacy_fields(const PackageData&, const ExportEntry&, TaggedPropertyBlock&);
const BootstrapType* property_enum(const PackageData&, const ExportEntry&, const TaggedProperty&);
std::string quote(std::string_view);
std::string object_ref(const PackageData&, i32);

}
