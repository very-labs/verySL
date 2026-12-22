#pragma once

#include "vsl/model/arena.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vsl::ext::detail_schema {

using i32 = std::int32_t;

struct DetailFieldMeta {
    std::string display_name;
    std::string category;
    std::string tooltip;
    std::string widget;
    std::string edit_condition;
    std::optional<double> clamp_min;
    std::optional<double> clamp_max;
    std::optional<double> ui_min;
    std::optional<double> ui_max;
    std::optional<bool> read_only;
    std::optional<bool> edit;
    std::optional<bool> edit_const;
    std::optional<bool> disable_edit_on_template;
    std::optional<bool> disable_edit_on_instance;
    std::optional<bool> hidden;
    std::optional<bool> advanced;
};

struct DataFieldDef {
    std::string name;
    std::string type_name;
    std::string default_value;  // stringified default if present
    DetailFieldMeta inline_meta;
};

struct DataTypeDef {
    std::string name;
    std::string kind;          // "Class", "Struct", "Enum"
    std::string parent_type;   // ParentClass / Base
    std::vector<DataFieldDef> fields;
    std::vector<std::pair<std::string, std::string>> enum_values;  // (name, display_name)
};

struct DetailGroupSpec {
    std::string title;
    std::string category;
    i32 order = 0;
    bool collapsed = false;
    std::vector<std::string> fields;  // field names or dot paths
};

struct DetailSchemaSpec {
    std::string name;
    std::string target_type;
    std::string view_name = "default";
    std::vector<std::string> hide_categories;
    std::vector<std::string> auto_expand_categories;
    std::vector<DetailGroupSpec> groups;
    std::unordered_map<std::string, DetailFieldMeta> field_overrides;  // keyed by field path
};

struct ProjectOptions {
    std::string view_name = "default";
    bool is_template_context = true;  // true => DisableEditOnTemplate locks field; false => DisableEditOnInstance locks field
    int max_struct_depth = 4;
};

struct DetailFieldView {
    std::string name;
    std::string path;           // dot-separated path, e.g. "LayoutData.Offsets.Left"
    std::string type_name;
    std::string display_name;
    std::string category;
    std::string tooltip;
    std::string widget;
    std::string value;          // live value from instance (or default)
    std::string default_value;
    std::string edit_condition;
    bool enabled = true;        // evaluated from edit_condition against live instance values
    bool read_only = false;
    bool hidden = false;
    bool advanced = false;
    std::optional<double> clamp_min;
    std::optional<double> clamp_max;
    std::vector<std::pair<std::string, std::string>> enum_choices;
    std::vector<DetailFieldView> children;
};

struct DetailGroupView {
    std::string title;
    std::string category;
    i32 order = 0;
    bool collapsed = false;
    std::vector<DetailFieldView> fields;
};

struct DetailTree {
    std::string target_type;
    std::string view_name;
    std::vector<std::string> base_types;
    std::vector<DetailGroupView> groups;
    std::vector<DetailFieldView> ungrouped_fields;
};

/// Renderer-agnostic Detail Presentation Registry & Projector.
/// Separates data/wire schemas from Detail/Inspector presentation schemas.
class DetailRegistry {
public:
    /// Load `Class`, `Struct`, and `Enum` definitions with inline or shared `#[Detail{...}]` metadata.
    bool load_type_schema(std::string_view vsl_src, std::string& err_out);

    /// Load one or more overlay `DetailSchema` definitions (with `DetailGroup` / `DetailField`).
    bool load_detail_schema(std::string_view vsl_src, std::string& err_out);

    const DataTypeDef* find_type(std::string_view name) const;
    const DetailSchemaSpec* find_detail_schema(std::string_view target_type,
                                               std::string_view view_name = "default") const;

    /// Project a target type + optional live instance Model + overlay DetailSchema into a DetailTree.
    DetailTree project(std::string_view target_type,
                       const Model* instance_model = nullptr,
                       const ProjectOptions& opts = {}) const;

private:
    std::unordered_map<std::string, DataTypeDef> types_;
    // key: target_type + "#" + view_name
    std::unordered_map<std::string, DetailSchemaSpec> detail_schemas_;
};

/// Serialize a `DetailTree` to deterministic JSON for ImGui / Web / VSCode Webview property panels.
std::string detail_tree_to_json(const DetailTree& tree);

}  // namespace vsl::ext::detail_schema
