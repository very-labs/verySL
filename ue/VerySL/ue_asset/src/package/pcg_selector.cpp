#include "pcg_selector.hpp"
#include "field_codec.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {
namespace {

constexpr std::array<std::string_view, 6> members = {
    "Selection", "DomainName", "AttributeName", "PropertyName", "ExtraNames", "ExtraProperty"
};

bool valid_member(const TaggedProperty& p) {
    const auto& t = p.type_nodes;
    if (p.flags || p.is_legacy_tag || p.array_index != 0) return false;
    if (p.name == "ExtraNames")
        return t.size() == 2 && t[0].name == "ArrayProperty" && t[0].inner_count == 1 &&
               t[1].name == "StrProperty" && !t[1].inner_count;
    const bool selection = p.name == "Selection";
    if (!selection && p.name != "ExtraProperty")
        return t.size() == 1 && t[0].name == "NameProperty" && !t[0].inner_count;
    return t.size() == 4 && t[0].name == "EnumProperty" && t[0].inner_count == 2 &&
           t[1].name == (selection ? "EPCGAttributePropertySelection" : "EPCGExtraProperties") &&
           t[1].inner_count == 1 && t[2].name == "/Script/PCG" && !t[2].inner_count &&
           t[3].name == (selection ? "IntProperty" : "ByteProperty") && !t[3].inner_count;
}

bool valid_enum(std::string_view key, std::string_view literal) {
    if (key == "Selection")
        return literal == "\"EPCGAttributePropertySelection::Attribute\"" ||
               literal == "\"EPCGAttributePropertySelection::Property\"" ||
               literal == "\"EPCGAttributePropertySelection::ExtraProperty\"";
    if (key == "ExtraProperty")
        return literal == "\"EPCGExtraProperties::Index\"" || literal == "\"EPCGExtraProperties::NumElements\"";
    return true;
}

bool edit_ids(const Model& m, u32 id, const TaggedPropertyBlock& block, std::span<u32> ids) {
    if (!id || id >= m.values.size()) return false;
    const auto& v = m.values[id];
    if (v.kind != ValueKind::Container || !v.payload || v.payload >= m.containers.size()) return false;
    const auto& c = m.containers[v.payload];
    if (c.kind != ContainerKind::Brace || c.entries_cnt != block.props.size()) return false;
    const auto entries = m.container_entries(static_cast<u32>(v.payload));
    if (entries.size() != block.props.size()) return false;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i] || entries[i] >= m.entries.size()) return false;
        const auto& e = m.entries[entries[i]];
        if (!e.head || e.head >= m.refs.size() || m.format_ref(e.head) != block.props[i].name ||
            e.params || e.mounts_cnt || e.typeargs_cnt || !e.tail || e.tail >= m.tails.size()) return false;
        const auto& t = m.tails[e.tail];
        if (t.kind != TailKind::Bind || !t.a || t.a >= m.values.size()) return false;
        ids[i] = t.a;
    }
    return true;
}

}

bool is_pcg_selector(std::string_view name) {
    return name == "PCGAttributePropertySelector" || name == "PCGAttributePropertyInputSelector" ||
           name == "PCGAttributePropertyOutputSelector" || name == "PCGAttributePropertyOutputNoSourceSelector";
}

bool pcg_selector(const PackageData& pkg, std::string_view name, std::span<const u8> bytes,
                  size_t& pos, const Model* model, u32 value_id, std::string& text, std::vector<u8>& encoded,
                  EditContext context) {
    const auto version = pkg.summary.find_custom_version("2763920D0F784B39986E4BB3A88D666D");
    if (!is_pcg_selector(name) || version < 25 || version > 27 || pkg.summary.ue5_version < 1017 ||
        pkg.summary.ue5_version > 1018 || pos > bytes.size()) return false;

    // FPCGAttributePropertySelector::Serialize registers its version but returns false, leaving tagged fields.
    const auto input = bytes.subspan(pos);
    TaggedPropertyBlock block;
    std::string error;
    if (!read_fields(pkg, input, block, error) || block.props.size() > members.size()) return false;
    std::array<u32, members.size()> ids{};
    if (model && !edit_ids(*model, value_id, block, ids)) return false;
    std::string result = "{ ";
    std::vector<u8> output;
    auto next = members.begin();
    for (size_t i = 0; i < block.props.size(); ++i) {
        const auto& p = block.props[i];
        next = std::find(next, members.end(), p.name);
        if (next == members.end() || !valid_member(p)) return false;
        ++next;
        std::string literal;
        if (!project(pkg, p, 0, literal) || !valid_enum(p.name, literal)) return false;
        if (!model) {
            if (i) result += ", ";
            result += p.name + " = " + literal;
            continue;
        }
        std::vector<u8> value;
        context.declaration = nullptr;
        if (!encode_edit_value(pkg, p, *model, ids[i], value, error, false, nullptr, context) ||
            value.size() > size_t(std::numeric_limits<i32>::max())) return false;
        if (p.type_nodes.front().name == "EnumProperty" && value != p.raw_value) {
            const auto& edited = model->values[ids[i]];
            if (edited.kind != ValueKind::String || edited.payload >= model->strings.size() ||
                !valid_enum(p.name, quote(model->str(u32(edited.payload))))) return false;
        }
        const auto size_offset = output.size() + p.size_field_offset - p.tag_offset;
        output.insert(output.end(), input.begin() + p.tag_offset, input.begin() + p.value_offset);
        const auto size = static_cast<i32>(value.size());
        std::memcpy(output.data() + size_offset, &size, sizeof(size));
        output.insert(output.end(), value.begin(), value.end());
    }
    if (model) {
        output.insert(output.end(), input.begin() + block.terminator_offset, input.begin() + block.bytes_consumed);
        encoded.insert(encoded.end(), output.begin(), output.end());
    } else text += result + " }";
    pos += block.bytes_consumed;
    return true;
}

}
