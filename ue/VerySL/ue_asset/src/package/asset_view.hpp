#pragma once

#include "asset_names.hpp"
#include "vsl/ext/ue_asset/asset_kind.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <cstddef>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace vsl::ext::ue_asset::detail {

using FieldPath = std::vector<std::variant<std::size_t, std::string>>;
struct AssetBinding {
    std::size_t object;
    FieldPath field;
    bool parent = false;
};
using AssetBindings = std::map<std::string, AssetBinding, std::less<>>;

enum class AssetNames { Short, Qualified };

bool project_asset(const PackageData&, std::string_view path, std::string_view digest, const CodecRegistry*,
                   Model&, std::string& error, AssetBindings* = nullptr, SerializationContext* = nullptr, bool decode = true,
                   AssetNames = AssetNames::Short);
bool rewrite_asset(std::span<const u8>, std::string_view path, const Model&, std::vector<u8>&, std::string& error,
                   const CodecRegistry*, const PackageReadOptions&);

namespace asset {

i32 object_index(const TaggedProperty&);
u32 member(const Model&, u32 parent, std::string_view name);
std::string_view string_at(const Model&, u32 parent, std::string_view name);

struct Object {
    std::string name, path, type;
    std::vector<std::size_t> children;
    AssetKind kind = AssetKind::Generic;
    bool declaration = false;
    i32 defaults = 0, prototype = 0;
};

struct Writer {
    const PackageData& pkg;
    const CodecRegistry* codecs;
    AssetBindings* bindings;
    SerializationContext* context;
    bool decode;
    bool editable = false;
    std::vector<Object> objects{};
    std::vector<std::size_t> roots{};
    std::string text{};
    std::map<std::size_t, std::string> graph{};
    std::set<std::string> scope_paths{};
    i32 scope = 0;

    std::string ref(i32 index) const;
    void collect();
    void object(std::size_t index);
    void bind(std::size_t index, const std::string& field, FieldPath path);
    void property(const TaggedProperty&, const std::string& name, std::size_t index,
                  const std::string& prefix, FieldPath path);
    void graphs(bool blueprint);
    bool connection(std::size_t index, const TaggedProperty& p, const std::string& key);
    bool variables(std::size_t index, const TaggedProperty& p, std::size_t field);
    void parameters(std::size_t index, const TaggedPropertyBlock& block, std::set<std::size_t>& hidden);
    bool rows(std::size_t index);
    bool strings(std::size_t index, const Model&);
    void declaration(std::size_t index, const Model&, std::set<std::string>& names);
    void native(std::size_t index, const TailReadResult&, const Model&, std::set<std::string>& names);
};

}
}
