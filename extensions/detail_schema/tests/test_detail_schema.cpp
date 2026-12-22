#include "vsl/ext/detail_schema/detail_projector.hpp"
#include "vsl/text/parser.hpp"

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg) {
    if (cond) ++g_pass;
    else {
        ++g_fail;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

using namespace vsl;
using namespace vsl::ext::detail_schema;

static std::string read_file_str(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

static const DetailFieldView* find_field(const std::vector<DetailFieldView>& fields,
                                         std::string_view name) {
    for (const auto& f : fields) {
        if (f.name == name) return &f;
    }
    return nullptr;
}

int main() {
    // 1. Verify detail_schema.vsl meta-profile parses cleanly
    {
        std::string src = read_file_str(std::string(VSL_DETAIL_EXT_DIR) + "/profiles/detail_schema.vsl");
        auto parsed = text::parse_text(src);
        check(!parsed.diags.has_errors() && parsed.model.root_entries.size() == 4,
              "detail_schema.vsl profile parses cleanly");
    }

    // 2. Data schema (Class/Struct/Enum inheritance + shared and inline metadata)
    const std::string data_schema = R"VSL(
package /demo/ui

EAlign : Enum {
    #[Detail{ display_name = "Align Left" }]
    Left
    #[Detail{ display_name = "Align Center" }]
    Center
    Right
}

Margin : Struct {
    Left : float32 = 0.0
    Top : float32 = 0.0
}

AnchorData : Struct {
    Offsets : Margin
}

PanelSlot : Class {
    #[!Internal]
    Parent : string
    bAutoSize : bool = false
}

CanvasPanelSlot : Class {
    ParentClass = PanelSlot
    LayoutData : AnchorData
    Alignment : EAlign = Left
    #[Detail{ edit = false }]
    NoEdit : float32 = 1.0
    #[Detail{ edit_const = true }]
    ConstField : float32 = 2.0
    #[Detail{ disable_edit_on_template = true }]
    InstanceOnly : float32 = 3.0
    #[Detail{ disable_edit_on_instance = true }]
    TemplateOnly : float32 = 4.0
    #[Detail{
        display_name = "Extra Margin",
        category = "Layout",
        tooltip = "Custom slider",
        clamp_min = -5.0,
        clamp_max = 10.0,
        edit_condition = "!bAutoSize"
    }]
    Extra : float32 = 0.0
}
!Internal = [Detail{ read_only = true, category = "Internal" }]
)VSL";

    // 3. Orthogonal overlay DetailSchema (two views for the same CanvasPanelSlot!)
    const std::string detail_overlay = R"VSL(
package /demo/ui/details

CanvasDefaultView : DetailSchema {
    TargetType = "CanvasPanelSlot"
    ViewName = "default"
    HideCategories = ["Internal"]
    AutoExpandCategories = ["Layout"]

    Group_Layout : DetailGroup {
        Title = "Slot Layout"
        Category = "Layout"
        Order = 1
        Collapsed = true
        Fields = ["LayoutData.Offsets.Left", "bAutoSize", "Extra"]
    }

    Override_AutoSize : DetailField {
        Path = "bAutoSize"
        DisplayName = "Size To Content"
        Widget = "checkbox"
    }
}

CanvasCompactView : DetailSchema {
    TargetType = "CanvasPanelSlot"
    ViewName = "compact"

    Group_Quick : DetailGroup {
        Title = "Quick"
        Order = 0
        Fields = ["bAutoSize", "Alignment"]
    }
}
)VSL";

    DetailRegistry reg;
    std::string err;
    check(reg.load_type_schema(data_schema, err), "load_type_schema succeeds");
    check(reg.load_detail_schema(detail_overlay, err), "load_detail_schema succeeds");

    // Live instance: bAutoSize = true -> Extra's EditCondition "!bAutoSize" must evaluate to disabled!
    auto inst_parsed = text::parse_text(R"VSL(
package /demo/inst
Slot_0 : CanvasPanelSlot {
    bAutoSize = true
    LayoutData {
        Offsets {
            Left = 24.0
            Top = 8.0
        }
    }
}
)VSL");

    ProjectOptions opts_tpl;
    opts_tpl.view_name = "default";
    opts_tpl.is_template_context = true;
    DetailTree tree = reg.project("CanvasPanelSlot", &inst_parsed.model, opts_tpl);

    check(tree.base_types.size() == 2 && tree.base_types[0] == "PanelSlot" &&
              tree.base_types[1] == "CanvasPanelSlot",
          "inheritance chain preserved (PanelSlot -> CanvasPanelSlot)");
    check(tree.groups.size() == 1 && tree.groups[0].title == "Slot Layout" &&
              !tree.groups[0].collapsed,
          "AutoExpandCategories overrides Collapsed = true on Layout group");
    check(tree.groups[0].fields.size() == 3, "DetailGroup collects 3 fields including nested path");
    if (tree.groups[0].fields.size() == 3) {
        const auto& left = tree.groups[0].fields[0];
        const auto& auto_sz = tree.groups[0].fields[1];
        const auto& extra = tree.groups[0].fields[2];
        check(left.path == "LayoutData.Offsets.Left" && left.value == "24",
              "recursive nested struct path & live value projected");
        check(auto_sz.display_name == "Size To Content" && auto_sz.widget == "checkbox" &&
                  auto_sz.value == "true",
              "overlay DetailField overrides DisplayName and Widget without touching data schema");
        check(extra.clamp_min && *extra.clamp_min == -5.0 &&
                  extra.clamp_max && *extra.clamp_max == 10.0 &&
                  !extra.enabled,
              "ClampMin/ClampMax preserved and EditCondition '!bAutoSize' evaluates to false");
    }

    // Check HideCategories + template vs instance readOnly rules
    const auto* parent_f = find_field(tree.ungrouped_fields, "Parent");
    const auto* no_edit = find_field(tree.ungrouped_fields, "NoEdit");
    const auto* const_f = find_field(tree.ungrouped_fields, "ConstField");
    const auto* inst_only = find_field(tree.ungrouped_fields, "InstanceOnly");
    const auto* tpl_only = find_field(tree.ungrouped_fields, "TemplateOnly");
    const auto* align_f = find_field(tree.ungrouped_fields, "Alignment");
    check(parent_f && parent_f->hidden && parent_f->read_only,
          "HideCategories hides Internal Parent field and keeps readOnly");
    check(no_edit && no_edit->read_only && const_f && const_f->read_only,
          "edit=false and edit_const=true derive readOnly=true");
    check(inst_only && inst_only->read_only && tpl_only && !tpl_only->read_only,
          "template context locks DisableEditOnTemplate and unlocks DisableEditOnInstance");
    check(align_f && align_f->enum_choices.size() == 3 &&
              align_f->enum_choices[0].second == "Align Left",
          "Enum choices carry DisplayName metadata");

    // Instance context flips TemplateOnly / InstanceOnly readOnly
    ProjectOptions opts_inst;
    opts_inst.is_template_context = false;
    DetailTree tree_inst = reg.project("CanvasPanelSlot", &inst_parsed.model, opts_inst);
    const auto* inst_only2 = find_field(tree_inst.ungrouped_fields, "InstanceOnly");
    const auto* tpl_only2 = find_field(tree_inst.ungrouped_fields, "TemplateOnly");
    check(inst_only2 && !inst_only2->read_only && tpl_only2 && tpl_only2->read_only,
          "instance context locks DisableEditOnInstance and unlocks DisableEditOnTemplate");

    // Second alternate view ("compact") on the exact same data schema!
    ProjectOptions opts_compact;
    opts_compact.view_name = "compact";
    DetailTree compact = reg.project("CanvasPanelSlot", &inst_parsed.model, opts_compact);
    check(compact.groups.size() == 1 && compact.groups[0].title == "Quick" &&
              compact.groups[0].fields.size() == 2,
          "alternate view ('compact') presents a different Detail layout for the same data type");

    // JSON projection for UI consumers
    std::string json = detail_tree_to_json(tree);
    check(json.find("\"targetType\":\"CanvasPanelSlot\"") != std::string::npos &&
              json.find("\"displayName\":\"Size To Content\"") != std::string::npos &&
              json.find("\"enumValues\":[") != std::string::npos,
          "detail_tree_to_json produces structured UI-ready JSON");

    std::cout << "Detail Presentation Schema tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
