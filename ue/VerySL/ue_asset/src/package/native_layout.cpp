#include "vsl/ext/ue_asset/native_layout.hpp"
#include "vsl/text/lexer.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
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
    // The VSL parser canonicalizes numeric -0.0 to +0.0.
    if (value == 0 && std::signbit(value)) { out += "\"-0.0\""; return true; }
    char buf[64];
    auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::general);
    if (ec != std::errc{}) return false;
    std::string_view s(buf, end - buf);
    out += s;
    if (s.find_first_of("eE.") == s.npos) out += ".0";
    return true;
}

} // namespace

u32 NativeLayoutRegistry::byte_size(std::string_view path) const {
    auto it = layouts_.find(std::string(path));
    return it == layouts_.end() ? 0 : it->second.size;
}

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
        layout.complete = ranges.front().first == 0 && ranges.back().second == layout.size;
        for (size_t i = 1; i < ranges.size(); ++i) {
            if (ranges[i].first != ranges[i - 1].second) layout.complete = false;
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
    if (wire == "f32") {
        const auto value = std::bit_cast<float>(u32(bits));
        // The shortest decimal for FLT_MAX exceeds FLT_MAX when parsed as a double.
        if (std::abs(value) == std::numeric_limits<float>::max()) return append_float(double(value), out);
        return append_float(value, out);
    }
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

namespace {

bool native_source(std::string_view vsl, std::string& source) {
    if (vsl.size() >= UINT32_MAX) return false;
    const auto lex = text::tokenize(vsl);
    if (lex.diags.has_errors()) return false;
    size_t start = 0;
    for (const auto& t : lex.tokens) {
        if (t.kind == text::TokKind::Int && t.text.find_first_of("xX") != t.text.npos) return false;
        if (t.kind != text::TokKind::Float || t.float_val != 0) continue;
        const auto significand = std::string_view(t.text).substr(0, t.text.find_first_of("eE"));
        if (significand.find_first_of("123456789") != significand.npos) return false;
        if (std::signbit(t.float_val)) {
            source += vsl.substr(start, t.offset - start);
            source += "\"-0.0\"";
            start = size_t(t.offset) + t.length;
        }
    }
    source += vsl.substr(start);
    return source.size() < UINT32_MAX;
}

bool scalar_bits(const Model& m, const ValueRec& value, std::string_view wire, u64& bits) {
    if (wire == "u64") {
        if (value.kind != ValueKind::String || value.payload >= m.strings.size()) return false;
        const auto s = m.str(static_cast<u32>(value.payload));
        if (s.empty() || (s.size() > 1 && s.front() == '0')) return false;
        auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), bits);
        return ec == std::errc{} && end == s.data() + s.size();
    }
    bits = value.payload;
    if (wire == "f32" || wire == "f64") {
        if (value.kind == ValueKind::String && value.payload < m.strings.size() &&
            m.str(static_cast<u32>(value.payload)) == "-0.0") {
            bits = wire == "f32" ? std::bit_cast<u32>(-0.0f) : std::bit_cast<u64>(-0.0);
            return true;
        }
        if (value.kind != ValueKind::Float) return false;
        const auto d = std::bit_cast<double>(bits);
        if (!std::isfinite(d)) return false;
        if (wire == "f64") return true;
        if (std::abs(d) > std::numeric_limits<float>::max()) return false;
        const auto f = static_cast<float>(d);
        if (f == 0 && d != 0) return false;
        bits = std::bit_cast<u32>(f);
        return true;
    }
    if (value.kind != ValueKind::Int) return false;
    if (wire == "u8") return bits <= UINT8_MAX;
    if (wire == "u32") return bits <= UINT32_MAX;
    if (wire == "i32") return std::in_range<i32>(std::bit_cast<i64>(bits));
    return wire == "i64";
}

u32 binding(const Model& m, u32 id) {
    if (!id || id >= m.entries.size()) return 0;
    const auto& e = m.entries[id];
    if (e.params || e.typeargs_cnt || e.mounts_cnt || !e.tail || e.tail >= m.tails.size()) return 0;
    const auto& t = m.tails[e.tail];
    return t.kind == TailKind::Bind ? t.a : 0;
}

} // namespace

bool NativeLayoutRegistry::Field::store(const Model& m, u32 id, bool partial, std::span<u8> bytes) const {
    if (!id || id >= m.values.size()) return false;
    const auto& value = m.values[id];
    if (children.empty()) {
        u64 bits;
        if (!scalar_bits(m, value, wire, bits)) return false;
        for (u32 i = 0; i < wire_width(wire); ++i) bytes[offset + i] = static_cast<u8>(bits >> (8 * i));
        return true;
    }
    if (value.kind != ValueKind::Container || !value.payload || value.payload >= m.containers.size() ||
        m.containers[value.payload].kind != ContainerKind::Brace) return false;
    const auto entries = m.container_entries(static_cast<u32>(value.payload));
    if (entries.empty() || (!partial && entries.size() != children.size())) return false;
    std::set<std::string_view> seen;
    for (auto entry : entries) {
        const auto child = binding(m, entry);
        if (!child) return false;
        const auto name = m.ref_simple_name(m.entries[entry].head);
        if (!name || !seen.insert(*name).second) return false;
        const auto it = children.find(std::string(*name));
        if (it == children.end() || !it->second.store(m, child, partial, bytes)) return false;
    }
    return true;
}

bool NativeLayoutRegistry::Layout::append(const Model& m, u32 id, std::span<const u8> original,
                                          std::vector<u8>& out) const {
    if (original.empty() ? !complete : original.size() != size) return false;
    std::vector<u8> bytes(size);
    std::copy(original.begin(), original.end(), bytes.begin());
    if (!root.store(m, id, !original.empty(), bytes)) return false;
    out.insert(out.end(), bytes.begin(), bytes.end());
    return true;
}

bool NativeLayoutRegistry::write_value(std::string_view path, std::span<const u8> original, std::string_view vsl,
                                       std::vector<u8>& out, std::string& error) const {
    auto it = layouts_.find(std::string(path));
    if (it == layouts_.end()) { error = "unknown native layout: " + std::string(path); return false; }
    if (!original.empty() && original.size() != it->second.size) { error = "native layout size mismatch"; return false; }
    if (original.empty() && !it->second.complete) { error = "native layout requires original bytes"; return false; }
    std::string source = "Native = ";
    if (!native_source(vsl, source)) { error = "invalid native literal"; return false; }
    auto parsed = text::parse_text(source);
    const auto& m = parsed.model;
    std::vector<u8> result;
    if (parsed.diags.has_errors() || m.root_entries.size() != 1 || !m.metadata_decls.empty() ||
        !it->second.append(m, binding(m, m.root_entries.front()), original, result)) {
        error = "invalid native fields or scalar range: " + std::string(path);
        return false;
    }
    out = std::move(result);
    error.clear();
    return true;
}

bool NativeLayoutRegistry::encode(std::string_view path, std::string_view vsl, std::vector<u8>& out,
                                  std::string& error) const {
    return write_value(path, {}, vsl, out, error);
}

bool NativeLayoutRegistry::rewrite(std::string_view path, std::span<const u8> original, std::string_view patch,
                                   std::vector<u8>& out, std::string& error) const {
    if (original.empty()) { error = "native rewrite requires original bytes"; return false; }
    return write_value(path, original, patch, out, error);
}

CodecCustomHook NativeLayoutRegistry::make_hook(std::string_view path) const {
    CodecCustomHook hook;
    const auto it = layouts_.find(std::string(path));
    if (it == layouts_.end()) return hook;
    auto layout = std::make_shared<const Layout>(it->second);
    hook.decode_vsl = [layout](std::span<const u8> bytes, size_t& pos,
                               const CodecVersionContext&, std::string& out) {
        if (pos > bytes.size() || bytes.size() - pos < layout->size) return false;
        std::string result;
        if (!layout->root.render(bytes.subspan(pos, layout->size), result)) return false;
        out = std::move(result);
        pos += layout->size;
        return true;
    };
    if (layout->complete) {
        hook.encode_value = [layout](const Model& m, u32 id, const CodecVersionContext&, std::vector<u8>& out) {
            return layout->append(m, id, {}, out);
        };
    }
    hook.rewrite = [layout](const Model& m, u32 id, const CodecVersionContext&, std::span<const u8> original,
                            std::vector<u8>& out) {
        return !original.empty() && layout->append(m, id, original, out);
    };
    return hook;
}

} // namespace vsl::ext::ue_asset
