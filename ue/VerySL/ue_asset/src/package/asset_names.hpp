#pragma once

#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

namespace vsl::ext::ue_asset::detail::asset {

inline std::string folded(std::string_view name) {
    std::string result(name);
    for (auto& c : result) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return result;
}

inline std::string identifier(std::string_view s) {
    if (s.empty() || s.find_first_of("\n\r\0", 0, 3) != s.npos) throw std::runtime_error("invalid UE name in asset declaration");
    if (s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == s.npos &&
        !(s.front() >= '0' && s.front() <= '9') && s != "package" && s != "using" && s != "null" && s != "true" &&
        s != "false" && s != "nan" && s != "inf") return std::string(s);
    std::string result = "`";
    for (char ch : s) {
        if (ch == '`') result += '`';
        result += ch;
    }
    return result + '`';
}

inline std::string reference(std::string_view path) {
    if (!path.starts_with('/')) throw std::runtime_error("expected an absolute UE path: " + std::string(path));
    std::string result;
    while (!path.empty()) {
        result += path.front() == ':' ? '.' : path.front();
        path.remove_prefix(1);
        const auto end = path.find_first_of("/.:");
        result += identifier(path.substr(0, end));
        if (end == path.npos) break;
        path.remove_prefix(end);
    }
    return result;
}

inline std::string field_name(const TaggedProperty& p, std::set<std::string>& names) {
    auto raw = p.name;
    if (p.array_index) raw += '[' + std::to_string(p.array_index) + ']';
    auto key = identifier(raw);
    if (names.contains(key) && (key == "base" || key == "class" || key == "metaclass")) key = '`' + key + '`';
    for (unsigned n = 1; !names.insert(key).second; ++n) key = identifier(raw + ':' + std::to_string(n));
    return key;
}

inline std::string field_type(const TaggedProperty& p) {
    const auto& t = p.type_nodes;
    if (t.size() >= 2 && t[0].name == "StructProperty") {
        auto name = identifier(t[1].name);
        if (t.size() >= 3 && t[2].name.starts_with('/')) return reference(t[2].name) + '.' + name;
        return name;
    }
    return identifier(t.empty() ? p.type_display : t[0].name);
}
}
