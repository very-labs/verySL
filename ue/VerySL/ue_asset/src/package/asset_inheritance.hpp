#pragma once

#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/sema/resolve.hpp"

#include <deque>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::detail::asset {

struct Instance;

struct Document {
    const Model& model;
    sema::LocalResolver resolver;
    std::string package;
    std::vector<Model::ScopeEntry> scopes;
    std::vector<Instance*> objects;

    explicit Document(const Model&);
    std::string object_path(u32 id, char separator = '.') const;
    RefRec qualified(Model& out, u32 id, bool external) const;
    Instance* find(std::string_view path, u32 ref) const;
};

struct Reference {
    const Document* origin = nullptr;
    u32 id = 0;
    Instance* target = nullptr;
    std::string name() const;
    u32 at(Model& out, std::string_view path, bool in_body) const;
};

struct Instance {
    const Document& doc;
    std::string_view path;
    u32 id;
    Reference head{}, type{}, base{}, defaults{};
    bool declaration = false;
    u8 state = 0;
};

struct Hierarchy {
    std::deque<Model> qualified;
    std::deque<Document> docs;
    std::deque<Instance> nodes;
    std::map<std::string, Instance*, std::less<>> external;
    std::vector<Instance*> order;

    Hierarchy(const Model&, std::span<const Model* const> dependencies = {});
    Hierarchy(const Hierarchy&) = delete;
    Hierarchy& operator=(const Hierarchy&) = delete;
    Reference bind(const Instance&, u32 ref, std::string_view member_name = {}) const;
};
}
