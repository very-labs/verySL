#include "offline_steps.hpp"
#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/ext/ue_asset/domain_views.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::offline {
namespace {

bool integer(std::string_view text, i32& result) {
    if (text.empty()) return false;
    const auto end = text.data() + text.size();
    const auto r = std::from_chars(text.data(), end, result);
    return r.ec == std::errc{} && r.ptr == end;
}

bool expression_class(std::string_view name, std::string_view path) {
    constexpr std::string_view allowed[] = {
        "Constant", "Constant2Vector", "Constant3Vector", "Constant4Vector", "Add", "Subtract", "Multiply",
        "Divide", "Power", "LinearInterpolate", "Clamp", "OneMinus", "ComponentMask", "AppendVector",
        "ScalarParameter", "VectorParameter", "TextureCoordinate", "TextureObject", "TextureObjectParameter",
        "TextureSample", "TextureSampleParameter2D"
    };
    constexpr std::string_view prefix = "/Script/Engine.MaterialExpression";
    if (!path.starts_with(prefix)) return false;
    const auto short_name = path.substr(prefix.size());
    return (name == short_name || name == path || name == path.substr(path.find('.') + 1)) &&
           std::ranges::find(allowed, short_name) != std::end(allowed);
}

bool expression(State& state, const ApplyStep& step, const DomainView& view) {
    std::array<u8, 16> guid{};
    if (!parse_ue_guid_to_disk(step.get("Guid"), guid) || guid == std::array<u8, 16>{})
        return state.fail("Expression requires a nonzero Guid");
    Targets matches;
    for (auto id : view.expressions) {
        const auto index = std::size_t(id - 1);
        TaggedPropertyBlock block;
        if (!state.properties(index, block)) return false;
        bool seen = false, match = false;
        for (const auto& p : block.props) {
            if (p.name != "MaterialExpressionGuid") continue;
            if (seen || p.array_index || p.type_nodes.size() < 2 || p.type_nodes[0].name != "StructProperty" ||
                p.type_nodes[1].name != "Guid" || p.raw_value.size() != guid.size())
                return state.fail("Invalid MaterialExpressionGuid property");
            seen = true;
            match = std::ranges::equal(p.raw_value, guid);
        }
        if (!match) continue;
        if (!matches.empty() || !expression_class(step.get("Class"), state.class_path(index)))
            return state.fail("Expression Guid is ambiguous or belongs to another class");
        for (auto axis : {"X", "Y"}) {
            if (!step.fields.contains(axis)) continue;
            const auto key = std::string("MaterialExpressionEditor") + axis;
            i32 expected = 0, actual = 0;
            bool found = false;
            for (const auto& p : block.props) {
                if (p.name != key) continue;
                if (found || p.array_index || p.flags || p.opaque_value || p.type_display != "IntProperty" ||
                    p.raw_value.size() != sizeof(actual))
                    return state.fail("Invalid material expression coordinate: " + key);
                found = true;
                std::memcpy(&actual, p.raw_value.data(), sizeof(actual));
            }
            if (!found || !integer(step.get(axis), expected))
                return state.fail("Missing or invalid material expression coordinate: " + key);
            if (actual == expected) continue;
            Model model;
            const auto value = model.add_value({std::bit_cast<u64>(i64(expected)), 0, ValueKind::Int});
            if (!state.set(index, key, model, value)) return false;
        }
        matches.push_back(index);
    }
    if (matches.empty()) return state.fail("Offline Expression requires an existing material expression");
    return state.bind(step, std::move(matches));
}

struct Pin {
    i32 source;
    i32 index = 0;
    std::array<i32, 5> mask{};

    bool matches(const MaterialLink& link) const {
        return link.source == source && link.output == index && link.mask == mask;
    }
};

bool output_pin(Pin& pin, std::string_view output, std::string_view path, bool reconnect) {
    if (reconnect && path != "/Script/Engine.MaterialExpressionScalarParameter" &&
        path != "/Script/Engine.MaterialExpressionVectorParameter") return false;
    const bool channels = path == "/Script/Engine.MaterialExpressionVectorParameter" ||
                          path == "/Script/Engine.MaterialExpressionTextureSample" ||
                          path == "/Script/Engine.MaterialExpressionTextureSampleParameter2D";
    constexpr std::string_view names[] = {"RGB", "R", "G", "B", "A", "RGBA"};
    auto& index = pin.index;
    if (!output.empty() && !integer(output, index)) {
        const auto it = std::ranges::find(names, output);
        if (!channels || it == std::end(names)) return false;
        index = static_cast<i32>(it - names);
    }
    if (index < 0 || index > (channels ? 5 : 0) || (reconnect && index > 4)) return false;
    auto& mask = pin.mask;
    if (channels) {
        mask[0] = 1;
        for (std::size_t i = 1; i < mask.size(); ++i)
            mask[i] = names[index].find("RGBA"[i - 1]) != std::string_view::npos;
    }
    return true;
}

const TaggedProperty* inline_input(const TaggedPropertyBlock& block, std::string_view owner, std::string_view name) {
    const TaggedProperty* found = nullptr;
    for (const auto& p : block.props) {
        if (p.name != name) continue;
        const auto& t = p.type_nodes;
        if (found || p.array_index || p.flags != 8 || p.opaque_value || p.has_opaque_children ||
            t.size() != 3 || t[0].name != "StructProperty" || t[0].inner_count != 1 ||
            t[1].inner_count != 1 || t[2].name != "/Script/Engine" || t[2].inner_count) return nullptr;
        if (owner == "/Script/Engine.MaterialEditorOnlyData") {
            constexpr std::string_view scalars[] = {"Roughness", "Metallic", "Specular", "Opacity", "OpacityMask", "AmbientOcclusion"};
            if (name == "BaseColor" || name == "EmissiveColor") {
                if (t[1].name != "ColorMaterialInput" || p.raw_value.size() != 56) return nullptr;
            } else if (std::ranges::find(scalars, name) == std::end(scalars) ||
                       t[1].name != "ScalarMaterialInput" || p.raw_value.size() != 44) return nullptr;
            if (std::ranges::any_of(std::span(p.raw_value).subspan(36, 4), [](u8 byte) { return byte != 0; })) return nullptr;
        } else {
            constexpr std::string_view binary[] = {"Add", "Subtract", "Multiply", "Divide"};
            constexpr std::string_view prefix = "/Script/Engine.MaterialExpression";
            if (!owner.starts_with(prefix) || std::ranges::find(binary, owner.substr(prefix.size())) == std::end(binary) ||
                (name != "A" && name != "B") || t[1].name != "ExpressionInput" || p.raw_value.size() != 36) return nullptr;
        }
        found = &p;
    }
    return found;
}

bool reconnect_input(State& state, const DomainView& view, const MaterialLink& current, const Pin& next, const Pin& previous) {
    const auto index = std::size_t(current.destination - 1);
    const auto owner = state.class_path(index);
    TaggedPropertyBlock block;
    if (!state.properties(index, block)) return false;
    const auto* input = inline_input(block, owner, current.input);
    if (!input || state.pkg.summary.ue4_version != 522 || state.pkg.summary.ue5_version != 1018 ||
        state.pkg.summary.licensee_version || state.pkg.exports[index].script_start_offset)
        return state.fail("Unsupported inline material input layout");
    if (next.matches(current)) return true;
    if (state.verify || !previous.matches(current))
        return state.fail("Material connection conflicts with the expected source, output or channel mask");
    const auto dependency = [&](const MaterialLink& link) {
        if (link.destination != current.destination || link.source != next.source || link.array_index ||
            link.input == current.input || !inline_input(block, owner, link.input)) return false;
        Pin pin{next.source, link.output};
        return output_pin(pin, {}, state.class_path(next.source - 1), true) && pin.matches(link);
    };
    if (current.source != next.source && !std::ranges::any_of(view.links, dependency))
        return state.fail("Reconnect requires an existing input dependency on the same destination");

    ExportRewrite edit{index, state.pkg.exports[index].raw_tail};
    const auto offset = input->value_offset;
    if (offset > edit.bytes.size() || input->raw_value.size() > edit.bytes.size() - offset ||
        !std::ranges::equal(input->raw_value, std::span(edit.bytes).subspan(offset, input->raw_value.size())))
        return state.fail("Material input payload offset mismatch");
    auto* data = edit.bytes.data() + offset;
    std::memcpy(data, &next.source, sizeof(i32));
    std::memcpy(data + 4, &next.index, sizeof(i32));
    std::memcpy(data + 16, next.mask.data(), next.mask.size() * sizeof(i32));
    return state.rewrite(std::span(&edit, 1));
}

bool connect(State& state, const ApplyStep& step, const DomainView& view) {
    const auto bound = [&](std::string_view name) -> i32 {
        const auto* targets = state.find(name);
        if (!targets || targets->size() != 1 || targets->front() >= state.pkg.exports.size()) return 0;
        const auto id = static_cast<i32>(targets->front() + 1);
        return std::ranges::find(view.expressions, id) == view.expressions.end() ? 0 : id;
    };
    const auto source = bound(step.get("From"));
    const auto root = view.editor_data ? view.editor_data : view.asset;
    const auto target = step.get("To").empty() ? root : bound(step.get("To"));
    if (!source || !target || source == target || step.get("Input").empty())
        return state.fail("Connect requires distinct bound expressions or a material root input");
    const bool reconnect = step.kind == "Reconnect";
    Pin next{source}, previous{reconnect ? bound(step.get("Previous")) : 0};
    if (!output_pin(next, step.get("Output"), state.class_path(source - 1), reconnect) ||
        (reconnect && (!previous.source || previous.source == target ||
                       !output_pin(previous, step.get("PreviousOutput"), state.class_path(previous.source - 1), true))))
        return state.fail("Invalid material source or output");
    const MaterialLink* match = nullptr;
    for (const auto& link : view.links) {
        if (link.destination != target || link.input != step.get("Input") || link.array_index != 0) continue;
        if (match || (!reconnect && !next.matches(link)))
            return state.fail("Material connection conflicts with the requested source, output or channel mask");
        match = &link;
    }
    if (!match) return state.fail("Offline Connect requires an existing material connection");
    if (target == root) return !reconnect || reconnect_input(state, view, *match, next, previous);
    std::unordered_multimap<i32, i32> inputs;
    for (const auto& link : view.links) inputs.emplace(link.destination, link.source);
    std::unordered_set<i32> seen;
    std::vector<i32> pending{source};
    while (!pending.empty()) {
        const auto node = pending.back();
        pending.pop_back();
        if (node == target) return state.fail("Material expression cycle");
        if (!seen.insert(node).second) continue;
        auto [first, last] = inputs.equal_range(node);
        for (; first != last; ++first) pending.push_back(first->second);
    }
    return !reconnect || reconnect_input(state, view, *match, next, previous);
}

bool parent(State& state, const DomainView& view, std::string& path) {
    const auto imported = [&](i32 id) -> const ImportEntry* {
        if (id >= 0 || std::size_t(-(id + 1)) >= state.pkg.imports.size()) return nullptr;
        const auto& entry = state.pkg.imports[-(id + 1)];
        if (entry.is_optional || (!entry.package_name.empty() && entry.package_name != "None")) return nullptr;
        return &entry;
    };
    const auto* object = imported(view.parent_material);
    if (!object || object->class_package != "/Script/Engine" || object->object_name.empty() ||
        (object->class_name != "Material" && object->class_name != "MaterialInstanceConstant"))
        return state.fail("Expected an existing material parent import");
    const auto* package = imported(object->outer_index);
    if (!package || package->outer_index || package->class_package != "/Script/CoreUObject" ||
        package->class_name != "Package" || !package->object_name.starts_with('/') ||
        package->object_name == state.plan.package || package->object_name.find('.') != std::string::npos ||
        object->object_name.find_first_of(".:/") != std::string::npos)
        return state.fail("Invalid material parent package import");
    path = package->object_name + "." + object->object_name;
    return true;
}

bool scalar(std::string_view text, float& value) {
    const std::string part(text);
    char* end = nullptr;
    errno = 0;
    value = std::strtof(part.c_str(), &end);
    return errno != ERANGE && end != part.c_str() && end == part.c_str() + part.size() && std::isfinite(value);
}

bool color(std::string_view text, std::array<float, 4>& values) {
    if (!text.starts_with('(') || !text.ends_with(')')) return false;
    text.remove_prefix(1);
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto end = text.find(i == 3 ? ')' : ',');
        if (end == text.npos) return false;
        auto part = text.substr(0, end);
        text.remove_prefix(end + 1);
        while (part.starts_with(' ')) part.remove_prefix(1);
        while (part.ends_with(' ')) part.remove_suffix(1);
        if (part.size() < 3 || part[0] != "RGBA"[i] || part[1] != '=' || !scalar(part.substr(2), values[i])) return false;
    }
    return text.empty();
}

bool parameter(State& state, const ApplyStep& step, const DomainView& view) {
    const auto type = step.get("Type"), name = step.get("Name"), text = step.get("Value");
    if (name.empty() || name == "None") return state.fail("Parameter requires a valid Name");
    DomainValue replacement;
    if (type == "Scalar") {
        float value;
        if (!scalar(text, value)) return state.fail("Invalid scalar parameter");
        replacement = value;
    } else if (type == "Vector") {
        std::array<float, 4> value{};
        if (!color(text, value)) return state.fail("Expected (R=...,G=...,B=...,A=...)");
        replacement = value;
    } else return state.fail("Offline Parameter supports Scalar and Vector overrides only");
    const auto field = std::string(type) + "ParameterValues";
    const MaterialParameter* match = nullptr;
    for (const auto& param : view.parameters) {
        if (param.owner != view.asset || param.name != name || param.field != field ||
            param.association != "GlobalParameter" || param.index != -1) continue;
        if (match) return state.fail("Ambiguous material parameter override");
        match = &param;
    }
    if (!match) return state.fail("Missing global material parameter override: " + std::string(name));
    for (const auto& current : view.editable) {
        if (current.owner != view.asset || current.field != field || current.element != match->element) continue;
        std::vector<u8> next;
        if (!rewrite_domain_value(state.bytes, view, current, replacement, next, state.error)) return false;
        return state.commit(std::move(next));
    }
    return state.fail("Material parameter override is not editable");
}

}

bool material(State& state, const ApplyStep& step) {
    const auto asset = static_cast<i32>(state.asset + 1);
    DomainView view;
    if (step.kind == "Parameter") {
        if (!read_domain_view(state.bytes, asset, view, state.error)) return false;
    } else if (!read_domain_view(state.pkg, asset, view, state.error)) return false;
    if (view.kind == DomainView::Kind::Material) {
        if (step.kind == "Expression") return expression(state, step, view);
        if (step.kind == "Connect" || step.kind == "Reconnect") return connect(state, step, view);
    } else if (state.class_path(state.asset) == "/Script/Engine.MaterialInstanceConstant") {
        std::string path;
        if (!parent(state, view, path)) return false;
        if (step.kind == "Parent") return path == step.get("Path") || state.fail("Material parent path mismatch");
        if (step.kind == "Parameter") return parameter(state, step, view);
    }
    return state.fail("Unsupported step for this material asset: " + step.kind);
}

}
