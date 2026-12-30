#include "material_input.hpp"
#include "field_codec.hpp"
#include "name_parts.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {
namespace {

bool layout(const PackageSummary& summary, std::string_view name, TaggedProperty& constant, size_t& width) {
    const auto core = summary.find_custom_version("CoreObject");
    const auto framework = summary.find_custom_version("FrameworkObject");
    if (core < 1 || core > 4 || framework < -1 || framework > 37) return false;
    if (framework < 31 && (summary.ue5_version || summary.ue4_version < 500 || summary.ue4_version > 522)) return false;
    if (name == "ExpressionInput" || name == "MaterialAttributesInput") {
        width = 0;
        return true;
    }
    width = 4;
    if (name == "ScalarMaterialInput") constant.type_nodes = {{"FloatProperty", 0}};
    else if (name == "ShadingModelMaterialInput" || name == "SubstrateMaterialInput")
        constant.type_nodes = {{"UInt32Property", 0}};
    else {
        std::string type;
        if (name == "ColorMaterialInput") {
            const auto version = summary.find_custom_version("FortniteMainBranch");
            if (version < 0 || version > 268) return false;
            type = version < 171 ? "Color" : "LinearColor";
            width = version < 171 ? 4 : 16;
        } else if (name == "VectorMaterialInput") {
            type = "Vector3f";
            width = 12;
        } else if (name == "Vector2MaterialInput") {
            type = "Vector2f";
            width = 8;
        } else return false;
        constant.type_nodes = {{"StructProperty", 1}, {type, 1}, {"/Script/CoreUObject", 0}};
    }
    return true;
}

constexpr std::array<std::string_view, 10> keys = {
    "Expression", "OutputIndex", "InputName", "Mask", "MaskR", "MaskG", "MaskB", "MaskA", "UseConstant", "Constant"
};

bool fields(const Model& m, u32 id, std::span<u32> result) {
    if (!id || id >= m.values.size()) return false;
    const auto& v = m.values[id];
    if (v.kind != ValueKind::Container || !v.payload || v.payload >= m.containers.size()) return false;
    const auto& c = m.containers[v.payload];
    if (c.kind != ContainerKind::Brace || c.entries_cnt != result.size()) return false;
    const auto entries = m.container_entries(static_cast<u32>(v.payload));
    if (entries.size() != result.size()) return false;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i] || entries[i] >= m.entries.size()) return false;
        const auto& e = m.entries[entries[i]];
        if (!e.head || e.head >= m.refs.size() || m.format_ref(e.head) != keys[i] || e.params || e.mounts_cnt ||
            e.typeargs_cnt || !e.tail || e.tail >= m.tails.size()) return false;
        const auto& t = m.tails[e.tail];
        if (t.kind != TailKind::Bind || !t.a || t.a >= m.values.size()) return false;
        result[i] = t.a;
    }
    return true;
}

struct InputHeader {
    std::array<i32, 10> words{};
    std::span<const u8> string_bytes;
    std::string name;
    size_t size = 0;
};

bool input_header(const PackageData& pkg, std::span<const u8> input, size_t width, InputHeader& header) {
    auto& words = header.words;
    if (input.size() < 12) return false;
    std::memcpy(words.data(), input.data(), 8);
    if (words[0] < 0 || size_t(words[0]) > pkg.exports.size() || words[1] < (words[0] ? 0 : -1)) return false;
    size_t end = 8;
    if (pkg.summary.find_custom_version("FrameworkObject") < 31) {
        i32 length;
        std::memcpy(&length, input.data() + end, 4);
        if (length < -1024 || length > 1024 || !read_string(input, end, header.name)) return false;
        header.string_bytes = input.subspan(8, end - 8);
        if (header.name.empty()) header.name = "None";
    } else {
        if (input.size() < 16) return false;
        std::memcpy(words.data() + 2, input.data() + end, 8);
        end += 8;
        if (words[2] < 0 || size_t(words[2]) >= pkg.names.size() || words[3] < 0) return false;
        header.name = pkg.names[words[2]];
        if (words[3]) header.name += "_" + std::to_string(words[3] - 1);
    }
    const size_t tail = width ? 24 : 20;
    if (input.size() - end < tail + width) return false;
    std::memcpy(words.data() + 4, input.data() + end, tail);
    header.size = end + tail;
    for (size_t i = 4; i < words.size(); ++i) if (words[i] != 0 && words[i] != 1) return false;
    return true;
}

}

bool material_link(const PackageData& pkg, const TaggedProperty& p, MaterialLink& link) {
    const auto& type = p.type_nodes;
    if (p.array_index || (p.flags & 0x20) || type.size() < 2 || type[0].name != "StructProperty" ||
        !(p.is_legacy_tag ? type.size() == 2 : type.size() == 3 && type[2].name == "/Script/Engine" && (p.flags & 8))) return false;
    TaggedProperty constant;
    size_t width;
    InputHeader header;
    const auto& words = header.words;
    if (!layout(pkg.summary, type[1].name, constant, width) || !input_header(pkg, p.raw_value, width, header) ||
        header.size + width != p.raw_value.size() || !words[0] || header.name != "None" || words[9]) return false;
    link.source = words[0];
    link.output = words[1];
    std::copy_n(words.begin() + 4, link.mask.size(), link.mask.begin());
    return true;
}

bool material_input(const PackageData& pkg, std::string_view short_name, std::span<const u8> bytes,
                    size_t& pos, const Model* model, u32 value_id, std::string& text, std::vector<u8>& encoded,
                    ReferenceProjection* refs, const ExportEntry* owner, bool restoring) {
    TaggedProperty constant;
    size_t width;
    if (!layout(pkg.summary, short_name, constant, width)) return false;
    InputHeader header;
    if (pos > bytes.size() || !input_header(pkg, bytes.subspan(pos), width, header)) return false;
    const size_t prefix = header.size;
    const auto input = bytes.subspan(pos, prefix + width);
    auto& words = header.words;

    const auto expression = refs && !model ? refs->render(words[0]) : object_ref(pkg, words[0]);
    if (expression.empty()) return false;
    const auto& name = header.name;
    const std::string_view use_constant = words[9] ? "true" : "false";
    std::string value;
    if (width) {
        constant.raw_value.assign(input.begin() + prefix, input.end());
        if (!project(pkg, constant, 0, value)) return false;
    }
    if (!model) {
        const auto emit = [&](size_t i, std::string_view literal) {
            text += i ? ", " : "{ ";
            text += keys[i];
            text += " = ";
            text += literal;
        };
        emit(0, expression);
        emit(1, std::to_string(words[1]));
        emit(2, quote(name));
        for (size_t i = 3; i < 8; ++i) emit(i, std::to_string(words[i + 1]));
        if (width) {
            emit(8, use_constant);
            emit(9, value);
        }
        text += " }";
    } else {
        std::array<u32, keys.size()> ids{};
        if (!fields(*model, value_id, std::span(ids).first(width ? 10 : 8))) return false;
        const auto literal = [&](size_t i, std::string_view expected) {
            const auto& v = model->values[ids[i]];
            if (v.kind == ValueKind::Null) return expected == "null";
            if (v.kind == ValueKind::String && v.payload < model->strings.size())
                return quote(model->str(static_cast<u32>(v.payload))) == expected;
            return v.kind == ValueKind::Ref && v.payload && v.payload < model->refs.size() &&
                   model->format_ref(static_cast<u32>(v.payload)) == expected;
        };
        const auto number = [&](size_t i, i32& result, i32 low, i32 high) {
            const auto& v = model->values[ids[i]];
            const auto n = std::bit_cast<i64>(v.payload);
            if (v.kind != ValueKind::Int || n < low || n > high) return false;
            result = static_cast<i32>(n);
            return true;
        };
        const auto old = words;
        if (!literal(0, expression)) {
            if (literal(0, "null")) words[0] = 0;
            else {
                const auto& link = model->values[ids[0]];
                if (link.kind != ValueKind::String || link.payload >= model->strings.size()) return false;
                const auto target = model->str(u32(link.payload));
                if (!target.starts_with("Export:") ||
                    std::from_chars(target.data() + 7, target.data() + target.size(), words[0]).ec != std::errc{} ||
                    words[0] <= 0 || size_t(words[0]) > pkg.exports.size() || !literal(0, object_ref(pkg, words[0]))) return false;
            }
        }
        if (!number(1, words[1], words[0] ? 0 : -1, INT32_MAX)) return false;
        std::vector<u8> renamed;
        if (!literal(2, quote(name))) {
            const auto& input_name = model->values[ids[2]];
            if (input_name.kind != ValueKind::String || input_name.payload >= model->strings.size()) return false;
            const auto next = model->str(u32(input_name.payload));
            if (!header.string_bytes.empty()) {
                if (next.empty() || next.size() > 4096 || !std::ranges::equal(encode_fstring_bytes(name), header.string_bytes)) return false;
                renamed = encode_fstring_bytes(next);
                std::string check;
                size_t end = 0;
                if (renamed.size() != header.string_bytes.size() || std::memcmp(renamed.data(), header.string_bytes.data(), 4) ||
                    !read_string(renamed, end, check) || end != renamed.size() || check != next) return false;
                header.string_bytes = renamed;
            } else {
                const auto [base, suffix] = split_name(next);
                const auto found = std::ranges::find(pkg.names, base);
                if (found == pkg.names.end() || base.empty() || found - pkg.names.begin() > INT32_MAX) return false;
                words[2] = i32(found - pkg.names.begin());
                words[3] = i32(suffix);
            }
        }
        for (size_t i = 3; i < 8; ++i) if (!number(i, words[i + 1], 0, 1)) return false;
        if (old[0] != words[0] || old[1] != words[1]) {
            if (!owner) return false;
            if (!restoring && !material_output(pkg, *owner, words[0], words[1]) &&
                (short_name != "ExpressionInput" || name != "None" ||
                 !std::equal(words.begin() + 1, words.end(), old.begin() + 1) ||
                 std::any_of(words.begin() + 4, words.end(), [](i32 v) { return v != 0; }) ||
                 !matching_attribute_outputs(pkg, *owner, old[0], words[0], words[1]))) return false;
        }
        std::vector<u8> replacement;
        if (width) {
            std::string error;
            if (literal(8, "true")) words[9] = 1;
            else if (literal(8, "false")) words[9] = 0;
            else return false;
            if (!encode_field_value(pkg, constant, *model, ids[9], replacement, error) ||
                replacement.size() != width) return false;
            if (constant.type_nodes.front().name == "UInt32Property" && replacement != constant.raw_value) return false;
        }
        const auto begin = encoded.size();
        encoded.resize(begin + prefix);
        auto* out = encoded.data() + begin;
        if (header.string_bytes.empty()) std::memcpy(out, words.data(), prefix);
        else {
            std::memcpy(out, words.data(), 8);
            std::memcpy(out + 8, header.string_bytes.data(), header.string_bytes.size());
            std::memcpy(out + 8 + header.string_bytes.size(), words.data() + 4, width ? 24 : 20);
        }
        encoded.insert(encoded.end(), replacement.begin(), replacement.end());
    }
    pos += input.size();
    return true;
}

}
