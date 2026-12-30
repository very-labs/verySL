#pragma once

#include "vsl/ext/ue_asset/offline_apply.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::offline {

using Targets = std::vector<std::size_t>;

struct State {
    const ApplyPlan& plan;
    const OfflineOptions& options;
    std::string& error;
    std::vector<u8> bytes;
    PackageData pkg;
    std::size_t asset = 0;
    bool verify = false;
    std::map<std::string, Targets, std::less<>> bindings;
    bool text_changed = false;

    bool fail(std::string reason);
    bool bind(const ApplyStep&, Targets indices);
    const Targets* find(std::string_view id) const;
    std::string class_path(std::size_t index) const;
    bool properties(std::size_t index, TaggedPropertyBlock& out);
    bool commit(std::vector<u8> next);
    bool rewrite(std::span<const ExportRewrite> edits);
    bool set(std::size_t index, std::string_view field, const Model& model, u32 id, i32 subscript = -1);
};

bool objects(State&, const ApplyStep&);
bool property(State&, const ApplyStep&);
bool graph(State&, const ApplyStep&);
bool material(State&, const ApplyStep&);
bool native(State&, const ApplyStep&);
bool string_entries(State&, std::span<const ApplyStep>);

}
