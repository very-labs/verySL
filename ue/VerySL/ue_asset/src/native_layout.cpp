#include "vsl/ext/ue_asset/native_layout.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

u32 member(const Model& m, u32 row, std::string_view name) {
    u32 result = kNullId;
    for (auto id : m.container_entries(m.body_container_of(row))) {
        if (m.format_ref(m.entries[id].head) != name) continue;
        if (result) return kNullId;
        result = id;
    }
    return result;
}

std::string text_member(const Model& m, u32 row, std::string_view name) {
    auto id = m.value_of_entry(member(m, row, name));
    if (!id || m.values[id].kind != ValueKind::String) return {};
    return std::string(m.str(static_cast<u32>(m.values[id].payload)));
}

bool number(const Model& m, u32 row, std::string_view name, u32& out) {
    auto id = m.value_of_entry(member(m, row, name));
    if (!id || m.values[id].kind != ValueKind::Int || m.values[id].payload > UINT32_MAX) return false;
    out = static_cast<u32>(m.values[id].payload);
    return true;
}

u32 wire_width(std::string_view wire) {
    if (wire == "u8") return 1;
    if (wire == "f32" || wire == "i32" || wire == "u32") return 4;
    if (wire == "f64" || wire == "i64" || wire == "u64") return 8;
    return 0;
}

bool identifier(std::string_view s) {
    constexpr std::string_view chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_0123456789";
    return !s.empty() && !(s.front() >= '0' && s.front() <= '9') && s.find_first_not_of(chars) == s.npos;
}

template<class T>
bool append_float(T value, std::string& out) {
    if (!std::isfinite(value)) return false;
    char buf[64];
    auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::general);
    if (ec != std::errc{}) return false;
    std::string_view s(buf, end - buf);
    out += s;
    if (s.find_first_of("eE.") == s.npos) out += ".0";
    return true;
}

} // namespace

bool NativeLayoutRegistry::load_files(const BootstrapLayers& files, std::string& error) {
    BootstrapRegistry reflection;
    return load_files(files, reflection, error);
}

bool NativeLayoutRegistry::load_files(const BootstrapLayers& files, BootstrapRegistry& reflection, std::string& error) {
    std::array<decltype(layouts_), 3> layers;
    auto collect = [&](const Model& m, size_t layer, std::string& why) {
        NativeLayoutRegistry part;
        if (!part.load_snapshot(m, why)) return false;
        layers.at(layer).merge(part.layouts_);
        if (part.layouts_.empty()) return true;
        why = "duplicate native layout in bootstrap layer: " + part.layouts_.begin()->first;
        return false;
    };
    if (!reflection.load_files(files, error, collect)) return false;
    layers[1].merge(layers[0]);
    layers[2].merge(layers[1]);
    layouts_.swap(layers[2]);
    return true;
}

bool NativeLayoutRegistry::load_snapshot(const Model& m, std::string& error) {
    error.clear();
    const auto root = m.root_entries.size() == 1 ? m.root_entries.front() : kNullId;
    if (!root) { error = "expected one UEReflection snapshot"; return false; }
    const auto& tail = m.tails[m.entries[root].tail];
    if (tail.kind != TailKind::Typed || m.types[tail.a].kind != TypeKind::Named) {
        error = "expected UEReflection";
        return false;
    }
    const auto type = m.format_ref(m.types[tail.a].a);
    if (type != "UEReflection" && type != "/ue/bootstrap/reflection/UEReflection") {
        error = "unexpected snapshot type " + type;
        return false;
    }
    u32 table = kNullId;
    for (auto id : m.container_entries(m.body_container_of(root))) {
        if (m.format_ref(m.entries[id].head) != "NativeLayouts") continue;
        if (table) { error = "duplicate NativeLayouts table"; return false; }
        table = id;
    }
    if (!table) {
        layouts_.clear();
        return true;
    }
    const auto list = m.body_container_of(table);
    if (!list || m.containers[list].kind != ContainerKind::Bracket) {
        error = "expected NativeLayouts array";
        return false;
    }
    decltype(layouts_) pending;
    for (auto row : m.container_entries(list)) {
        auto path = text_member(m, row, "Struct");
        auto fields = m.body_container_of(member(m, row, "Fields"));
        Layout layout;
        if (path.empty() || pending.contains(path) || !number(m, row, "Size", layout.size) || !layout.size ||
            !fields || m.containers[fields].kind != ContainerKind::Bracket || m.container_entries(fields).empty()) {
            error = "invalid or duplicate NativeLayouts row: " + path;
            return false;
        }
        std::vector<std::pair<u32, u32>> ranges;
        for (auto item : m.container_entries(fields)) {
            auto name = text_member(m, item, "Name");
            auto wire = text_member(m, item, "Wire");
            u32 offset, width;
            if (!number(m, item, "Offset", offset) || !number(m, item, "Width", width) || !width ||
                width != wire_width(wire) || width > layout.size || offset > layout.size - width) {
                error = "invalid wire or byte range: " + path + "." + name;
                return false;
            }
            ranges.emplace_back(offset, offset + width);
            Field* field = &layout.root;
            std::string_view rest(name);
            for (unsigned depth = 0;; ++depth) {
                auto dot = rest.find('.');
                auto part = rest.substr(0, dot);
                if (depth >= 32 || !identifier(part) || !field->wire.empty()) {
                    error = "invalid native field path: " + path + "." + name;
                    return false;
                }
                field = &field->children[std::string(part)];
                if (dot == rest.npos) break;
                rest.remove_prefix(dot + 1);
            }
            if (!field->children.empty() || !field->wire.empty()) {
                error = "duplicate native field: " + path + "." + name;
                return false;
            }
            field->wire = std::move(wire);
            field->offset = offset;
        }
        std::sort(ranges.begin(), ranges.end());
        for (size_t i = 1; i < ranges.size(); ++i) {
            if (ranges[i].first < ranges[i - 1].second) {
                error = "overlapping native fields: " + path;
                return false;
            }
        }
        pending.emplace(std::move(path), std::move(layout));
    }
    layouts_.swap(pending);
    return true;
}

bool NativeLayoutRegistry::Field::render(std::span<const u8> bytes, std::string& out) const {
    if (!children.empty()) {
        out += "{ ";
        bool first = true;
        for (const auto& [key, child] : children) {
            if (!first) out += ", ";
            first = false;
            out += key + " = ";
            if (!child.render(bytes, out)) return false;
        }
        out += " }";
        return true;
    }
    u64 bits = 0;
    for (u32 i = 0; i < wire_width(wire); ++i) bits |= u64(bytes[offset + i]) << (8 * i);
    if (wire == "f32") return append_float(std::bit_cast<float>(u32(bits)), out);
    if (wire == "f64") return append_float(std::bit_cast<double>(bits), out);
    if (wire == "i32") out += std::to_string(std::bit_cast<i32>(u32(bits)));
    else if (wire == "i64") out += std::to_string(std::bit_cast<i64>(bits));
    else if (wire == "u64") out += "\"" + std::to_string(bits) + "\"";
    else out += std::to_string(bits);
    return true;
}

bool NativeLayoutRegistry::decode(std::string_view path, std::span<const u8> bytes,
                                  std::string& out, std::string& error) const {
    const auto it = layouts_.find(std::string(path));
    if (it == layouts_.end()) { error = "unknown native layout: " + std::string(path); return false; }
    if (bytes.size() != it->second.size) { error = "native layout size mismatch"; return false; }
    std::string result;
    if (!it->second.root.render(bytes, result)) { error = "non-finite native value"; return false; }
    error.clear();
    out = std::move(result);
    return true;
}

CodecCustomHook NativeLayoutRegistry::make_hook(std::string_view path) const {
    CodecCustomHook hook;
    const auto it = layouts_.find(std::string(path));
    if (it == layouts_.end()) return hook;
    hook.decode_vsl = [layout = it->second](std::span<const u8> bytes, size_t& pos,
                                           const CodecVersionContext&, std::string& out) {
        if (pos > bytes.size() || bytes.size() - pos < layout.size) return false;
        std::string result;
        if (!layout.root.render(bytes.subspan(pos, layout.size), result)) return false;
        out = std::move(result);
        pos += layout.size;
        return true;
    };
    return hook;
}

} // namespace vsl::ext::ue_asset
