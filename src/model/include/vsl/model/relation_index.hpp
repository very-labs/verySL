#pragma once

#include "vsl/model/arena.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl {

struct RelationEdge {
    std::string from;
    std::string to;
    RefRole role = RefRole::Value;
};

class RelationIndex {
public:
    static RelationIndex build(const Model& m);

    bool has_path(std::string_view path) const;
    std::vector<std::string> all_paths() const;
    std::vector<RelationEdge> outgoing(std::string_view path) const;
    std::vector<RelationEdge> incoming(std::string_view path) const;
    std::vector<std::string> find_by_meta(std::string_view tag) const;
    std::vector<std::string> dependency_closure(std::string_view path) const;
    std::vector<std::string> reverse_closure(std::string_view path) const;
    std::vector<std::vector<std::string>> find_cycles() const;

private:
    std::vector<std::string> paths_;
    std::unordered_map<std::string, u32> path_to_id_;
    std::vector<std::vector<RelationEdge>> out_;
    std::vector<std::vector<RelationEdge>> in_;
    std::unordered_map<std::string, std::vector<std::string>> meta_index_;

    std::vector<std::string> closure(std::string_view path, bool reverse) const;
};

}  // namespace vsl
