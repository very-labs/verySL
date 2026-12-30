#include "local_export.hpp"

#include "asset_names.hpp"
#include "field_codec.hpp"
#include "name_parts.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/physics_codec.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

using Bytes = std::span<const u8>;
constexpr std::string_view setup = "/Script/Engine.BodySetup";

bool default_body(const PackageData& pkg, const ExportEntry& body) {
    const auto& s = pkg.summary;
    const CodecVersionContext ctx{s.ue4_version, s.ue5_version, s.package_flags, s.legacy_file_version, &s.custom_versions, &pkg, {}, &body};
    TaggedPropertyBlock block;
    Bytes tail;
    std::string error;
    return body.object_flags == 8 && !body.super_index && !body.template_index && body.raw_tail.size() == 32 &&
           body.object_name.starts_with("BodySetup_") && body.class_index < 0 &&
           field_detail::reflected_class_path(pkg, body.class_index) == setup &&
           read_export_properties(pkg, body, body.raw_tail, block, tail, error) && block.props.empty() && block.bytes_consumed == 8 &&
           skip_object_guid(tail) && tail.size() == 20 && physics_tail_allows_relocation("BodySetup", tail, ctx);
}

bool bulk_indices(Bytes bytes, const PackageData& pkg, size_t mesh) {
    const auto& last = pkg.exports.back();
    const auto start = last.serial_offset + last.raw_tail.size();
    if (start > bytes.size() || bytes.size() - start <= 4 || bytes.size() > INT32_MAX ||
        !std::ranges::equal(bytes.last(4), std::array<u8, 4>{0xc1, 0x83, 0x2a, 0x9e})) return false;
    const auto data = bytes.subspan(start, bytes.size() - start - 4);
    if (data.size() % 4) return false;
    const auto n = i32(data.size() / 4);
    const std::array<i32, 6> header{1, n, i32(data.size()), 0, 0, n};
    std::array<u8, sizeof(header)> pattern;
    std::memcpy(pattern.data(), header.data(), sizeof(header));
    const auto& exp = pkg.exports[mesh];
    TaggedPropertyBlock block;
    Bytes tail;
    std::string error;
    if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) || !skip_object_guid(tail)) return false;
    const auto match = std::ranges::search(tail, pattern);
    if (match.empty()) return false;
    const Bytes copy(match.end(), tail.end());
    return copy.size() >= data.size() && std::ranges::equal(copy.first(data.size()), data) && std::ranges::search(copy, pattern).empty();
}

}

bool detail::DestructionBody::validate(const PackageData& pkg, size_t owner, bool paired, i32& original) {
    const auto& s = pkg.summary;
    if (!pkg.reflection || s.legacy_file_version != -3 || s.ue4_version != 401 || s.ue5_version || s.package_flags || s.licensee_version ||
        pkg.exports.size() != 5 + size_t(paired) || owner >= 5) return false;
    const auto& exp = pkg.exports[owner];
    if (exp.super_index || exp.outer_index || exp.class_index >= 0 || exp.object_flags != 11 ||
        field_detail::reflected_class_path(pkg, exp.class_index) != "/Script/Engine.DestructibleMesh") return false;
    const auto* prop = pkg.reflection->find_property("/Script/Engine.SkeletalMesh", "BodySetup");
    if (!prop || prop->kind != "ObjectProperty" || prop->array_dim != 1 || prop->target != setup || !pkg.reflection->find_type(setup)) return false;
    original = 0;
    i32 fracture = 0;
    bool metadata = false, thumbnail = false;
    for (size_t i = 0; i < 5; ++i) {
        if (i == owner) continue;
        const auto& child = pkg.exports[i];
        const auto cls = field_detail::reflected_class_path(pkg, child.class_index);
        if (!child.outer_index && cls == "/Script/CoreUObject.MetaData") { metadata = true; continue; }
        if (child.outer_index != i32(owner + 1) || child.super_index || child.class_index >= 0) return false;
        if (cls == "/Script/UnrealEd.SceneThumbnailInfo") thumbnail = true;
        else if (cls == "/Script/Engine.DestructibleFractureSettings") fracture = i32(i + 1);
        else if (cls == setup && default_body(pkg, child)) original = i32(i + 1);
        else return false;
    }
    if (!original || !metadata || !thumbnail || !fracture) return false;
    TaggedPropertyBlock fields;
    Bytes tail;
    std::string error;
    if (!read_export_properties(pkg, exp, exp.raw_tail, fields, tail, error) || fields.control_ext || !skip_object_guid(tail) || tail.empty()) return false;
    constexpr std::array<std::string_view, 8> order{"DefaultDestructibleParameters", "FractureEffects", "BodySetup", "FractureSettings",
                                                    "SourceStaticMesh", "LODInfo", "ThumbnailInfo", "RetargetBasePose"};
    if (!std::ranges::equal(fields.props, order, {}, &TaggedProperty::name) ||
        fields.props[0].type_display != "StructProperty(DestructibleParameters)" || fields.props[2].type_display != "ObjectProperty" ||
        fields.props[2].array_index || fields.props[2].flags || fields.props[3].type_display != "ObjectProperty" ||
        fields.props[3].raw_value != encode_object_property_bytes(fracture)) return false;
    if (!paired) return fields.props[2].raw_value == encode_object_property_bytes(original);
    const auto& body = pkg.exports[original - 1];
    const auto& next = pkg.exports.back();
    const auto [name, number] = field_detail::split_name(body.object_name);
    return next.outer_index == body.outer_index && next.class_index == body.class_index && default_body(pkg, next) &&
           number && number < INT32_MAX && next.object_name == std::string(name) + "_" + std::to_string(number) &&
           std::ranges::equal(Bytes(next.raw_tail).first(12), Bytes(body.raw_tail).first(12)) && next.raw_tail != body.raw_tail &&
           std::ranges::count_if(pkg.exports, [&](const auto& item) {
               return item.outer_index == next.outer_index && asset::folded(item.object_name) == asset::folded(next.object_name);
           }) == 1;
}

bool detail::DestructionBody::prepare(Bytes source, size_t mesh, const std::array<u32, 4>& guid, std::vector<u8>& prepared,
                                      i32& body, LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    error.clear();
    const auto fail = [&](const char* reason) { if (error.empty()) error = reason; return false; };
    PackageData before, after;
    std::array<u8, 16> identity;
    std::memcpy(identity.data(), guid.data(), identity.size());
    i32 old = 0, previous = 0;
    if (!opts.reflection || opts.undo || opts.receipt || source.size() >= size_t(INT32_MAX - 128) || guid == std::array<u32, 4>{} ||
        !std::ranges::search(source, identity).empty() || !read_ue_uasset(source, before, error, opts) ||
        !validate(before, mesh, false, old) || !bulk_indices(source, before, mesh)) return fail("expected an uncooked legacy destruction setup and fresh GUID");
    std::vector<u8> staged, check;
    if (!directory(source, mesh, old - 1, identity, staged, error)) return fail("unsupported legacy destruction directory");
    if (!read_ue_uasset(staged, after, error, opts) || !validate(after, mesh, true, previous) || old != previous ||
        !bulk_indices(staged, after, mesh) || !std::ranges::equal(identity, Bytes(after.exports.back().raw_tail).subspan(12, 16)))
        return fail("invalid replacement destruction setup");
    for (size_t i = 0; i < before.exports.size(); ++i) {
        if (before.exports[i].raw_tail != after.exports[i].raw_tail) return fail("existing destruction export changed");
    }
    LocalExportReceipt saved;
    saved.owner = mesh;
    saved.body_source = package_blake3(source);
    saved.body_prepared = package_blake3(staged);
    if (!saved.restore(staged, check, error) || !std::ranges::equal(check, source)) return fail("legacy destruction setup did not reverse");
    receipt = std::move(saved);
    body = i32(after.exports.size());
    prepared.swap(staged);
    return true;
}

bool prepare_ue_destruction_body(Bytes source, size_t mesh, const std::array<u32, 4>& guid, std::vector<u8>& prepared,
                                 i32& body, LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    return detail::DestructionBody::prepare(source, mesh, guid, prepared, body, receipt, error, opts);
}

}
