#pragma once

#include "vsl/model/arena.hpp"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::ext::ue_asset {

using BootstrapMetadata = std::unordered_map<std::string, std::string>;

struct BootstrapProperty {
    std::string name, kind, target, direction, flags;
    std::optional<std::string> default_value;
    u32 array_dim = 1;
    std::shared_ptr<const BootstrapProperty> element, key, value;
    BootstrapMetadata metadata;
};

struct BootstrapFunction {
    std::string path, name, flags;
    std::vector<BootstrapProperty> parameters;
    BootstrapMetadata metadata;
    std::string member_guid;
};

struct BootstrapEnumValue {
    std::string name, value;
    bool hidden = false;

    bool selectable() const {
        return !hidden && !name.empty() && name != "MAX" && !name.ends_with("::MAX") && !name.ends_with("_MAX");
    }
};

struct BootstrapType {
    std::string path, kind, super, flags;
    std::vector<BootstrapProperty> fields, parameters;
    std::vector<BootstrapFunction> functions;
    std::vector<BootstrapEnumValue> values;
    std::vector<std::string> interfaces;
    BootstrapMetadata metadata;
    std::vector<BootstrapProperty> deprecated_fields;
};

struct BootstrapDefault {
    std::string value;
    bool unstable = false, config = false;
};

struct BootstrapMaterialPins {
    struct Input { std::string name, field; };
    struct Output { std::string name; u32 mask = 0; };
    std::vector<Input> inputs;
    std::vector<Output> outputs;
};

struct BootstrapMaterialAttribute {
    std::string guid, name, property, display_name;
    u64 value_type = 0;
    u32 frequency = 0;
    std::array<double, 4> default_value{};
};

struct BootstrapModule {
    std::string module, platform, plugin, plugin_version, fingerprint;
    bool binary_available = false;
};

struct BootstrapCustomVersion {
    std::string guid, module, name;
    std::int32_t version = 0;
};

struct BootstrapExtension {
    std::string module, domain, key;
    u32 version = 0;
    BootstrapMetadata values;
};

struct BootstrapK2Node {
    std::string class_path, super, module, status, reason;
    bool is_abstract = false;
};

struct BootstrapK2Pin {
    std::string name, direction, category, subcategory, type_object, default_value;
    u8 container = 0;
    bool hidden = false, is_reference = false, is_const = false;
};

struct BootstrapK2Action {
    std::string class_path, action, graph, module;
    bool is_static = false;
    std::vector<BootstrapK2Pin> pins;
};

struct BootstrapLayers {
    std::vector<std::string> engine, fork_overrides, project_overrides;
};

class BootstrapRegistry {
public:
    // Pointers remain valid until the next successful replacement of this registry.
    bool load_snapshot(const Model& model, std::string& error);
    bool load_text(std::string_view source, std::string& error);
    bool load_files(const BootstrapLayers& files, std::string& error);
    using Visitor = std::function<bool(const Model&, size_t layer, std::string& error)>;
    bool load_files(const BootstrapLayers& files, std::string& error, const Visitor& visit);
    size_t type_count() const;
    std::vector<const BootstrapType*> types() const;
    const BootstrapModule* build_module(std::string_view name) const;
    std::vector<const BootstrapModule*> build_modules() const;
    std::string resolve(std::string_view kind, std::string_view path) const;
    const BootstrapType* find_type(std::string_view path) const;
    std::string super_of(std::string_view path) const;
    bool is_a(std::string_view path, std::string_view base) const;
    const BootstrapProperty* find_property(std::string_view path, std::string_view name) const;
    const BootstrapProperty* find_serialized_property(std::string_view path, std::string_view name) const;
    const BootstrapFunction* find_function(std::string_view path, std::string_view name) const;
    struct Declaration { std::string owner, name; };
    Declaration declaration(std::string_view path, std::string_view name, bool function) const;
    const BootstrapDefault* cdo_default(std::string_view class_path, std::string_view field,
                                        u32 index = 0, std::string_view subobject = {}) const;
    const BootstrapDefault* object_default(std::string_view object, std::string_view field, u32 index = 0) const;
    const BootstrapDefault* struct_default(std::string_view path, std::string_view field, u32 index = 0) const;
    const BootstrapMaterialPins* material_pins(std::string_view class_path) const;
    const BootstrapMaterialAttribute* material_attribute(std::string_view guid) const;
    const std::string* panel_slot(std::string_view panel) const;
    const BootstrapCustomVersion* custom_version(std::string_view guid) const;
    const BootstrapExtension* extension(std::string_view module, std::string_view domain, std::string_view key) const;
    std::vector<const BootstrapExtension*> extensions() const;
    const BootstrapK2Node* k2_node(std::string_view class_path) const;
    const BootstrapK2Action* k2_action(std::string_view class_path, std::string_view action = "Default",
                                       std::string_view graph = "EventGraph") const;
    std::vector<const BootstrapK2Node*> k2_nodes() const;
    std::vector<const BootstrapK2Action*> k2_actions() const;

private:
    struct Index;
    std::shared_ptr<const Index> index_;
};

} // namespace vsl::ext::ue_asset
