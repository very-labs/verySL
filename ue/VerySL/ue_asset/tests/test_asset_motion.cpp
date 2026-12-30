#include "../src/package/asset_motion.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;
namespace asset = vsl::ext::ue_asset::detail::asset;

namespace {
void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

Model parse(std::string_view text) {
    auto result = text::parse_text(text);
    if (result.diags.has_errors()) throw std::runtime_error(result.diags.items.front().message);
    return std::move(result.model);
}

void curves() {
    PackageData pkg;
    pkg.summary.ue5_version = 1018;
    pkg.names = {"None", "Keys", "ArrayProperty", "StructProperty", "RichCurveKey"};
    PropertyWriteSpec keys;
    keys.name = "Keys";
    keys.type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 1}, {"RichCurveKey", 0}};
    keys.payload.resize(4 + 2 * 27);
    keys.payload[0] = 2;
    keys.payload[4] = 2;
    keys.payload[4 + 13] = 128;
    keys.payload[4 + 14] = 63;
    TaggedPropertyBlock block;
    block.props.resize(2);
    auto& p = block.props[1];
    p.name = "FloatCurves";
    p.array_index = 2;
    p.type_nodes = {{"StructProperty", 1}, {"RichCurve", 1}, {"/Script/Engine", 0}};
    std::string error;
    check(encode_tagged_property(pkg, keys, p.raw_value, error), error);
    p.raw_value.resize(p.raw_value.size() + 8);
    vsl::ext::ue_asset::detail::AssetBindings bindings;
    asset::Writer writer{pkg, nullptr, &bindings, nullptr, true};
    auto& obj = writer.objects.emplace_back();
    obj.path = "Curve";
    obj.type = "/Script/Engine.CurveVector";
    std::set<std::string> names;
    auto project = [&] { return asset::motion_property(writer, 0, block, 1, names); };
    check(project() && writer.text.starts_with("Z = "), "sparse vector axis");
    check(std::get<std::size_t>(bindings.at("Curve.Z").field.at(1)) == 1, "bind original property");
    auto edited = writer.text;
    const auto first = edited.find("Time = 0.0");
    check(first != edited.npos && edited.find("Time = 0.0", first + 1) != edited.npos &&
          edited.find("ArriveTangent = 1.0") != edited.npos, "equal times and tangent");
    edited.replace(edited.find("Value = 0.0"), 11, "Value = 2.5");
    auto model = parse(edited);
    std::vector<u8> bytes;
    check(encode_field_value(pkg, p, model, model.value_of_entry(model.root_entries.front()), bytes, error), error);
    check(bytes != p.raw_value && bytes.size() == p.raw_value.size(), "editable curve");
    const auto before = writer.text;
    check(!project(), "reserved name");
    p.array_index = 3;
    check(!project(), "invalid vector index");
    p.array_index = 0;
    block.props[0] = p;
    check(!project(), "duplicate axis");
    block.props[0].name = "X";
    check(!project(), "later field collision");
    block.props[0] = {};
    p.type_nodes[2].name = "/Script/Other";
    check(!project(), "wrong curve struct");
    p.type_nodes[2].name = "/Script/Engine";
    obj.type = "/Script/Other.CurveVector";
    check(!project() && writer.text == before && names.size() == 1 && bindings.size() == 1, "atomic fallback");
    obj.type = "/Script/Engine.CurveLinearColor";
    for (p.array_index = 3; p.array_index >= 0; --p.array_index)
        check(project() && names.contains(std::string(1, "RGBA"[p.array_index])), "color axis");
    obj.type = "/Script/Engine.CurveFloat";
    p.array_index = 0;
    p.name = "FloatCurve";
    check(project() && names.contains("Value"), "float curve");
}

void sequence() {
    const std::string source = R"(Shot : /Script/LevelSequence.LevelSequence {
        MovieScene = Shot.Scene
        Scene : /Script/MovieScene.MovieScene {
            Spawnables = [{ Guid = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", Name = "Same", ObjectTemplate = Shot.Actor }]
            Possessables = [{ Guid = "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB", Name = "Same", ParentGuid = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" }]
            ObjectBindings = [
                { ObjectGuid = "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB", Tracks = [Shot.B, Shot.B] }
                { ObjectGuid = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", Tracks = [Shot.A] }
            ]
            TickResolution = { Numerator = 24000 }
            DisplayRate = { Numerator = 30 }
        }
    })";
    auto model = parse(source);
    asset::resolve_motion(model);
    auto view = text::print_model(model);
    check(view.find("Possessable =") < view.find("Shot.B") && view.find("Shot.B") < view.find("Spawnable =") &&
          view.find("Spawnable =") < view.find("ObjectTemplate = Shot.Actor") &&
          view.find("ObjectTemplate = Shot.Actor") < view.rfind("Shot.A") && view.find("ParentGuid") != view.npos &&
          view.find("Shot.B") != view.rfind("Shot.B") && view.find("24000") != view.npos && view.find("30") != view.npos,
          "match by GUID, preserve parent, repeats, order and rates");
    check(parse(view).structural_equals(model), "sequence text round trip");
    asset::resolve_motion(model);
    check(text::print_model(model) == view, "stable resolved sequence");
    for (auto id : {std::string(32, 'A'), std::string(32, '0'), std::string(32, 'C'), std::string("invalid")}) {
        auto invalid = source;
        invalid.replace(invalid.find(std::string(32, 'B')), 32, id);
        auto original = parse(invalid);
        asset::resolve_motion(original);
        check(original.structural_equals(parse(invalid)), "ambiguous or absent binding");
    }
    for (auto tracks : {"Tracks : ArrayProperty", "Tracks = [1]", "Tracks = [Shot.A], `Tracks:1` = [Shot.B]"}) {
        auto invalid = source;
        constexpr std::string_view key = "Tracks = [Shot.A]";
        invalid.replace(invalid.find(key), key.size(), tracks);
        auto original = parse(invalid);
        asset::resolve_motion(original);
        check(original.structural_equals(parse(invalid)), "unsupported or duplicate tracks");
    }
}

void animation() {
    const std::string source = R"(Action : /Script/Engine.AnimMontage {
        SlotAnimTracks = [{ SlotName = "Body", AnimTrack = { AnimSegments = [
            { AnimReference = Clip, StartPos = 1, AnimStartTime = 2, AnimEndTime = 3 }
            { AnimReference = Clip, StartPos = 4, AnimStartTime = 5, AnimEndTime = 6 }
            { AnimReference = Clip, StartPos = 7, AnimStartTime = 8, AnimEndTime = 9 }
        ] } }]
        Skeleton = Rig
    }
    Rig : /Script/Engine.Skeleton { BoneTree = [{ TranslationRetargetingMode = "Animation" }] })";
    auto model = parse(source);
    asset::resolve_motion(model);
    auto expected = source;
    expected.erase(expected.find("AnimTrack = { "), 14);
    expected.erase(expected.find("] } }") + 1, 2);
    check(model.structural_equals(parse(expected)), "ordered slot ranges, repeated clip and unchanged skeleton");
    auto incomplete = source;
    incomplete.replace(incomplete.find("AnimEndTime"), 11, "Unknown");
    auto fallback = parse(incomplete);
    asset::resolve_motion(fallback);
    check(fallback.structural_equals(parse(incomplete)), "missing endpoint");
}
}

int main() {
    try {
        curves();
        sequence();
        animation();
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
