#include "asset_motion.hpp"
#include "field_codec.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::detail::asset {

bool motion_property(Writer& writer, std::size_t index, const TaggedPropertyBlock& block,
                     std::size_t field, std::set<std::string>& names) {
    if (index >= writer.objects.size() || field >= block.props.size()) return false;
    const auto& obj = writer.objects[index];
    const auto& p = block.props[field];
    std::string key;
    if (obj.type == "/Script/Engine.CurveFloat" && p.name == "FloatCurve" && !p.array_index) key = "Value";
    else if (p.name == "FloatCurves" && p.array_index >= 0) {
        std::string_view axes;
        if (obj.type == "/Script/Engine.CurveVector") axes = "XYZ";
        if (obj.type == "/Script/Engine.CurveLinearColor") axes = "RGBA";
        if (std::size_t(p.array_index) >= axes.size()) return false;
        key = axes[p.array_index];
    } else return false;

    const auto& t = p.type_nodes;
    if (t.size() < 2 || t[0].name != "StructProperty" || t[1].name != "RichCurve" ||
        (t.size() > 2 && t[2].name != "/Script/Engine") || p.opaque_value || p.has_opaque_children ||
        (p.flags & 0x20u) || !p.reflected_type.empty() || names.contains(key)) return false;
    for (const auto& other : block.props) {
        if (&other != &p && other.name == p.name && other.array_index == p.array_index) return false;
        if (!other.array_index && other.name == key) return false;
    }
    const auto path = obj.path + '.' + key;
    if ((writer.bindings && writer.bindings->contains(path)) || writer.scope_paths.contains(key)) return false;
    std::string value;
    if (!field_detail::project_references(writer.pkg, p, [&](i32 id) { return writer.ref(id); }, value)) return false;
    names.insert(key);
    writer.text += key + " = " + value + '\n';
    writer.bind(index, key, {"Properties", field});
    return true;
}

namespace {
std::span<const u32> fields(const Model& m, u32 entry) {
    return m.container_entries(m.body_container_of(entry));
}

bool list(const Model& m, u32 entry) {
    const auto body = m.body_container_of(entry);
    return body && m.containers[body].kind == ContainerKind::Bracket;
}

bool record(const Model& m, u32 entry) {
    const auto body = m.body_container_of(entry);
    if (!body || m.containers[body].kind != ContainerKind::Brace) return false;
    std::set<std::string_view> names;
    for (auto field : fields(m, entry)) {
        const auto name = m.ref_simple_name(m.entries[field].head);
        if (!name || !names.insert(*name).second) return false;
    }
    return true;
}

bool typed(const Model& m, u32 entry, std::string_view type) {
    const auto& tail = m.tails[m.entries[entry].tail];
    return tail.kind == TailKind::Typed && m.types[tail.a].kind == TypeKind::Named &&
           m.format_ref(m.types[tail.a].a) == type;
}

bool reference_at(const Model& m, u32 parent, std::string_view name) {
    return m.values[m.value_of_entry(member(m, parent, name))].kind == ValueKind::Ref;
}

std::string guid(const Model& m, u32 entry, std::string_view key) {
    std::string id(string_at(m, entry, key));
    if (id.size() != 32 || id.find_first_not_of('0') == id.npos) return {};
    for (auto& c : id) {
        if (c >= 'a' && c <= 'f') c -= 'a' - 'A';
        else if (!(c >= 'A' && c <= 'F') && !(c >= '0' && c <= '9')) return {};
    }
    return id;
}

void replace(Model& m, u32 entry, const std::vector<u32>& ids) {
    auto& body = m.containers[m.body_container_of(entry)];
    const auto [off, count] = m.push_chld(ids);
    body.entries_off = off;
    body.entries_cnt = count;
}

void bindings(Model& m, u32 scene) {
    const auto objects = member(m, scene, "ObjectBindings");
    if (!list(m, objects) || fields(m, objects).empty() || !record(m, scene)) return;
    struct Target { u32 entry; const char* role; };
    std::map<std::string, Target> targets;
    const auto spawned = member(m, scene, "Spawnables");
    const auto possessed = member(m, scene, "Possessables");
    for (auto group : {spawned, possessed}) {
        if (!group) continue;
        if (!list(m, group)) return;
        for (auto target : fields(m, group)) {
            auto id = guid(m, target, "Guid");
            if (id.empty() || !record(m, target) || m.entries[target].head || m.tails[m.entries[target].tail].kind != TailKind::Bare ||
                (group == spawned && !reference_at(m, target, "ObjectTemplate"))) return;
            if (!targets.emplace(id, Target{target, group == spawned ? "Spawnable" : "Possessable"}).second) return;
        }
    }
    std::vector<std::pair<u32, Target>> matches;
    for (auto binding : fields(m, objects)) {
        auto it = targets.find(guid(m, binding, "ObjectGuid"));
        const auto tracks = member(m, binding, "Tracks");
        if (it == targets.end() || !record(m, binding) || !list(m, tracks) ||
            member(m, binding, "Spawnable") || member(m, binding, "Possessable")) return;
        for (auto track : fields(m, tracks))
            if (m.entries[track].head || m.values[m.value_of_entry(track)].kind != ValueKind::Ref) return;
        matches.emplace_back(binding, it->second);
        targets.erase(it);
    }
    if (!targets.empty()) return;
    for (const auto& [binding, target] : matches) {
        const auto part = m.add_part({.name = m.intern_string(target.role)});
        const auto [off, count] = m.push_chld({part});
        auto& entry = m.entries[target.entry];
        entry.head = m.add_ref({.parts_off = off, .parts_cnt = count});
        auto tail = m.tails[entry.tail];
        tail.kind = TailKind::Bind;
        entry.tail = m.add_tail(tail);
        const auto children = fields(m, target.entry);
        std::vector<u32> details(children.begin(), children.end());
        std::erase(details, member(m, target.entry, "Guid"));
        replace(m, target.entry, details);
        const auto original = fields(m, binding);
        std::vector<u32> joined(original.begin(), original.end());
        joined.insert(std::ranges::find(joined, member(m, binding, "Tracks")), target.entry);
        replace(m, binding, joined);
    }
    const auto original = fields(m, scene);
    std::vector<u32> kept(original.begin(), original.end());
    for (auto group : {spawned, possessed}) if (group && !fields(m, group).empty()) std::erase(kept, group);
    replace(m, scene, kept);
}

void montage(Model& m, u32 root) {
    const auto slots = member(m, root, "SlotAnimTracks");
    if (!list(m, slots)) return;
    std::vector<std::pair<u32, u32>> tracks;
    for (auto slot : fields(m, slots)) {
        const auto track = member(m, slot, "AnimTrack");
        if (!record(m, slot) || !track || !record(m, track) || fields(m, track).size() != 1 || member(m, slot, "AnimSegments") ||
            string_at(m, slot, "SlotName").empty()) return;
        const auto segments = member(m, track, "AnimSegments");
        if (!list(m, segments)) return;
        for (auto segment : fields(m, segments)) {
            if (!record(m, segment) || !reference_at(m, segment, "AnimReference")) return;
            for (auto name : {"StartPos", "AnimStartTime", "AnimEndTime"}) {
                const auto kind = m.values[m.value_of_entry(member(m, segment, name))].kind;
                if (kind != ValueKind::Float && kind != ValueKind::Int) return;
            }
        }
        tracks.emplace_back(track, segments);
    }
    for (auto [track, segments] : tracks) m.entries[track] = m.entries[segments];
}
}

void resolve_motion(Model& asset) {
    for (auto root : asset.root_entries) {
        if (typed(asset, root, "/Script/Engine.AnimMontage")) montage(asset, root);
        if (!typed(asset, root, "/Script/LevelSequence.LevelSequence")) continue;
        const auto scene = member(asset, root, "MovieScene");
        if (!scene) continue;
        if (typed(asset, scene, "/Script/MovieScene.MovieScene")) bindings(asset, scene);
        else {
            const auto& ref = asset.values[asset.value_of_entry(scene)];
            if (ref.kind != ValueKind::Ref) continue;
            const auto path = asset.format_ref(static_cast<u32>(ref.payload));
            const auto prefix = asset.format_ref(asset.entries[root].head) + '.';
            for (auto child : fields(asset, root)) {
                if (typed(asset, child, "/Script/MovieScene.MovieScene") &&
                    path == prefix + asset.format_ref(asset.entries[child].head)) {
                    bindings(asset, child);
                    break;
                }
            }
        }
    }
}

}
