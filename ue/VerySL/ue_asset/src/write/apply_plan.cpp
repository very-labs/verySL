#include "vsl/ext/ue_asset/apply_plan.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/json/json.hpp"
#include "vsl/model/validate.hpp"

#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

using Fields = std::map<std::string, u32, std::less<>>;
struct Shape { std::string_view name, required, optional; };
constexpr Shape shapes[] = {
    {"UEApply", "Class Steps", "Parent RowStruct SourceBlake3"},
    {"UEGroup", "Steps", ""},
    {"NativeSet", "Schema Field Value", "Target Path"},
#define VSL_APPLY_STEP(kind, domain, required, optional) {#kind, required, optional},
#include "VerySLApplySteps.inl"
#undef VSL_APPLY_STEP
};

bool plain(const EntryRec& e) {
    return e.tail && !e.params && !e.mounts_cnt && !e.typeargs_cnt;
}

bool identifier(std::string_view s) {
    return !s.empty() && s.size() <= 128 && !(s.front() >= '0' && s.front() <= '9') &&
           s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") == s.npos;
}

bool valid_package(std::string_view s) {
    if (!s.starts_with("/Game/") || s.size() > 512 || s.ends_with('/') || s.find("//") != s.npos) return false;
    for (unsigned char ch : s) {
        if (ch < 128 && ch != '/' && ch != '_' && !(ch >= '0' && ch <= '9') &&
            !(ch >= 'a' && ch <= 'z') && !(ch >= 'A' && ch <= 'Z')) return false;
    }
    return true;
}

std::string_view word(std::string_view& names) {
    const auto end = names.find(' ');
    const auto name = names.substr(0, end);
    names.remove_prefix(end == names.npos ? names.size() : end + 1);
    return name;
}

struct Declaration {
    std::string kind;
    Fields fields;
};

struct Compiler {
    ApplyPlan& plan;
    Model& m;
    std::string& error;
    std::map<std::string, Declaration, std::less<>> declarations;
    Fields constants;
    std::set<std::string_view> used, referenced;
    std::map<std::string_view, std::string_view> bindings;
    std::size_t budget = 1u << 20;
    std::size_t remaining = 8u << 20;

    bool fail(std::string message) { error = std::move(message); return false; }

    bool declare(u32 id, std::string& root) {
        const auto& e = m.entries[id];
        auto name = m.ref_simple_name(e.head).value_or("");
        if (!plain(e) || !identifier(name) || name == "Asset" || name == "CDO" ||
            declarations.contains(name) || constants.contains(name)) return fail("invalid or duplicate plan id: " + m.format_ref(e.head));
        const auto& t = m.tails[e.tail];
        if (t.kind == TailKind::Bind) {
            constants.emplace(name, t.a);
            return true;
        }
        const auto body = m.body_container_of(id);
        if (t.kind != TailKind::Typed || m.types[t.a].kind != TypeKind::Named || !t.b || !body ||
            (m.tails[t.b].kind != TailKind::Body && m.tails[t.b].kind != TailKind::Bare) ||
            m.containers[body].kind != ContainerKind::Brace)
            return fail("expected a typed plan step: " + std::string(name));
        auto& d = declarations[std::string(name)];
        d.kind = m.format_ref(m.types[t.a].a);
        const Shape* shape = nullptr;
        for (const auto& s : shapes) if (d.kind == s.name) shape = &s;
        if (!shape) return fail("unknown plan step type: " + d.kind);
        if (d.kind == "UEApply") {
            if (!root.empty()) return fail("multiple UEApply declarations");
            root = name;
        }
        for (auto field : m.container_entries(body)) {
            const auto& f = m.entries[field];
            const std::string key = m.format_ref(f.head);
            if (!plain(f) || m.tails[f.tail].kind != TailKind::Bind || !identifier(key) ||
                !d.fields.emplace(key, m.value_of_entry(f)).second) return fail(d.kind + ": invalid or duplicate field " + key);
            bool allowed = false;
            for (auto keys : {shape->required, shape->optional})
                while (!keys.empty()) if (word(keys) == key) allowed = true;
            if (!allowed) return fail(d.kind + ": unexpected field " + key);
        }
        auto keys = shape->required;
        while (!keys.empty()) {
            auto key = word(keys);
            if (!d.fields.contains(key)) return fail(d.kind + ": missing " + std::string(key));
        }
        return true;
    }

    bool resolve(u32 id, unsigned depth) {
        if (!id || depth > 32 || !budget) return fail("cyclic or oversized plan value");
        --budget;
        auto& v = m.values[id];
        if (v.kind == ValueKind::Eval) {
            auto name = m.ref_simple_name(static_cast<u32>(v.payload)).value_or("");
            auto it = constants.find(name);
            if (it == constants.end()) return fail("unresolved plan value: " + std::string(name));
            referenced.emplace(it->first);
            if (!resolve(it->second, depth + 1)) return false;
            v = m.values[it->second];
        } else if (v.kind == ValueKind::Container) {
            for (auto child : m.container_entries(static_cast<u32>(v.payload)))
                if (!resolve(m.value_of_entry(child), depth + 1)) return false;
        }
        return true;
    }

    bool render(u32 id, std::string& out, unsigned depth = 0) {
        if (depth > 32 || !budget) return fail("plan value expansion limit");
        --budget;
        const auto& v = m.values[id];
        const auto index = static_cast<u32>(v.payload);
        auto append = [&](std::string_view text) {
            if (text.size() > remaining || text.find('\0') != text.npos) return fail("invalid or oversized plan value");
            remaining -= text.size();
            out += text;
            return true;
        };
        switch (v.kind) {
        case ValueKind::String: {
            const auto s = m.str(index);
            if (s.find('\0') != s.npos || s.size() > remaining) return fail("invalid or oversized string");
            if (!depth) return append(s);
            return append(json::dump(json::Value::string(std::string(s))));
        }
        case ValueKind::Int: return append(std::to_string(std::bit_cast<i64>(v.payload)));
        case ValueKind::Float: {
            char buf[64];
            const double d = std::bit_cast<double>(v.payload);
            auto r = std::to_chars(buf, buf + sizeof buf, d, std::chars_format::general);
            if (!std::isfinite(d) || r.ec != std::errc{}) return fail("invalid floating point value");
            return append(std::string_view(buf, r.ptr));
        }
        case ValueKind::Ref: {
            if (m.refs[index].scope != RefScope::Abs && !m.ref_simple_name(index)) return fail("expected a local id or absolute path");
            const auto name = m.format_ref(index);
            if (name.find('`') != name.npos || name.find('#') != name.npos) return fail("use a quoted string for a nonstandard path");
            return append(name);
        }
        case ValueKind::Container: {
            if (m.containers[index].kind == ContainerKind::Paren) return fail("use a record or list as a property value");
            const bool list = m.containers[index].kind == ContainerKind::Bracket;
            std::set<std::string> keys;
            if (!append("(")) return false;
            bool first = true;
            for (auto item : m.container_entries(index)) {
                const auto& e = m.entries[item];
                if (!plain(e) || m.tails[e.tail].kind != (list ? TailKind::Bare : TailKind::Bind) || (list && e.head))
                    return fail("invalid tuple item");
                if (!first && !append(",")) return false;
                first = false;
                if (!list) {
                    const std::string key = m.format_ref(e.head);
                    if (!identifier(key) || !keys.insert(key).second) return fail("invalid or duplicate struct member: " + key);
                    if (!append(key) || !append("=")) return false;
                }
                if (!render(m.value_of_entry(e), out, depth + 1)) return false;
            }
            return append(")");
        }
        default: return fail("unsupported plan value; use an explicit UE literal");
        }
    }

    bool expand(std::string_view id, unsigned depth) {
        auto it = declarations.find(id);
        if (it == declarations.end()) return fail("unknown step: " + std::string(id));
        const auto& [name, d] = *it;
        if (depth > 32 || !used.insert(name).second) return fail("cycle, duplicate step or group depth exceeded: " + name);
        if (d.kind == "UEApply" || d.kind == "UEGroup") {
            auto steps = d.fields.at("Steps");
            if (!resolve(steps, 0)) return false;
            const auto& v = m.values[steps];
            if (v.kind != ValueKind::Container || m.containers[v.payload].kind != ContainerKind::Bracket ||
                !m.containers[v.payload].entries_cnt) return fail("Steps requires a nonempty list of references");
            for (auto child : m.container_entries(static_cast<u32>(v.payload))) {
                const auto& e = m.entries[child];
                const auto& ref = m.values[m.value_of_entry(e)];
                if (!plain(e) || e.head || m.tails[e.tail].kind != TailKind::Bare || ref.kind != ValueKind::Ref)
                    return fail("expected a named step reference");
                if (!expand(m.format_ref(static_cast<u32>(ref.payload)), depth + 1)) return false;
            }
            return true;
        }
        auto& step = plan.steps.emplace_back();
        step.id = name;
        step.kind = d.kind;
        for (const auto& [key, value] : d.fields) {
            auto& text = step.fields[key];
            if (!resolve(value, 0) || !render(value, text)) return false;
            if (key == "Value" || key == "Default") step.value_id = value;
            if (d.kind == "NativeSet" && key == "Path") {
                const auto& v = m.values[value];
                if (v.kind != ValueKind::Container || m.containers[v.payload].kind != ContainerKind::Bracket ||
                    !m.containers[v.payload].entries_cnt || m.containers[v.payload].entries_cnt > 8)
                    return fail(name + ": Path must be a list of 1 to 8 string or integer selectors");
                for (auto id : m.container_entries(u32(v.payload))) {
                    const auto kind = m.values[m.value_of_entry(id)].kind;
                    if (kind != ValueKind::String && kind != ValueKind::Int) return fail(name + ": invalid native selector");
                }
                step.path_id = value;
                continue;
            }
            if ((key == "Notes" || (d.kind == "StringEntry" && key == "Value")) && m.values[value].kind != ValueKind::String)
                return fail(name + ": expected a quoted string for " + key);
            if (key != "Value" && key != "Default" && key != "Notes" && (text.empty() || m.values[value].kind == ValueKind::Container))
                return fail(name + ": expected a nonempty scalar " + key);
            if (key == "From" || key == "To" || key == "Previous" || key == "Parent" || key == "Widget" || key == "Target") {
                if (key == "Target" && (text == "Asset" || text == "CDO")) continue;
                const auto found = bindings.find(text);
                if (found == bindings.end()) return fail(name + ": object must be bound by an earlier step: " + text);
                const auto kind = found->second;
                if (((d.kind == "Link" || d.kind == "Disconnect") && kind != "Event" && kind != "Call") ||
                    ((d.kind == "Connect" || d.kind == "Reconnect") && kind != "Expression") ||
                    ((key == "Widget" || d.kind == "Widget") && kind != "Widget") || (d.kind == "Component" && kind != "Component"))
                    return fail(name + ": incompatible binding: " + text);
            }
        }
        if (d.kind == "Subobject" || d.kind == "Widget" || d.kind == "Slot" || d.kind == "Expression" ||
            d.kind == "Component" || d.kind == "Event" || d.kind == "Call") bindings.emplace(name, d.kind);
        return true;
    }

    bool run(std::span<const u8> base, bool create) {
        if (!validate(m, &error, {.max_depth = 128})) return false;
        plan.package = m.format_ref(m.package_ref);
        if (!valid_package(plan.package) || m.package_mounts_cnt || !m.usings.empty() || m.root_entries.size() > 4096)
            return fail("expected a single /Game/ package with local declarations only");
        std::string root;
        std::set<std::string> ids{"asset", "cdo"};
        for (auto id : m.root_entries) {
            if (!declare(id, root)) return false;
            std::string key = m.format_ref(m.entries[id].head);
            for (auto& c : key) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if (!ids.insert(key).second) return fail("case-insensitive duplicate plan id: " + key);
        }
        if (root.empty()) return fail("missing UEApply declaration");
        const auto& header = declarations.at(root).fields;
        auto read = [&](const char* key, std::string& out) {
            auto found = header.find(key);
            if (found == header.end()) return true;
            if (!resolve(found->second, 0) || !render(found->second, out)) return false;
            return !out.empty() || fail(std::string("empty ") + key);
        };
        if (!read("Class", plan.asset_class) || !read("Parent", plan.parent) || !read("RowStruct", plan.row_struct) ||
            !read("SourceBlake3", plan.source_blake3)) return false;
        if (!plan.asset_class.starts_with("/Script/") || (!plan.parent.empty() && plan.asset_class != "/Script/Engine.Blueprint" &&
            plan.asset_class != "/Script/UMGEditor.WidgetBlueprint") || (!plan.row_struct.empty() && plan.asset_class != "/Script/Engine.DataTable"))
            return fail("Class must be a native class path; Parent and RowStruct require a matching asset type");
        if (create) {
            if (!base.empty() || !plan.source_blake3.empty()) return fail("creation cannot have a baseline");
            if (plan.asset_class == "/Script/Engine.DataTable" && plan.row_struct.empty()) return fail("new DataTable requires RowStruct");
        } else {
            PackageData pkg;
            if (base.empty() || !read_ue_uasset(base, pkg, error)) return fail("invalid plan baseline: " + error);
            const auto digest = package_blake3(base);
            if (!plan.source_blake3.empty() && plan.source_blake3 != digest) return fail("stale SourceBlake3");
            plan.source_blake3 = digest;
            if (pkg.summary.folder_name.starts_with("/Game/") && pkg.summary.folder_name != plan.package)
                return fail("baseline package name differs from plan");
        }
        if (!expand(root, 0)) return false;
        if (used.size() != declarations.size() || referenced.size() != constants.size()) return fail("unconsumed step or constant");
        return true;
    }
};

}

std::string_view ApplyStep::get(std::string_view key) const {
    auto it = fields.find(key);
    return it == fields.end() ? std::string_view{} : std::string_view(it->second);
}

bool compile_apply_plan(const Model& m, std::span<const u8> base, bool create, ApplyPlan& out, std::string& error) {
    ApplyPlan plan;
    plan.values = m;
    Compiler compiler{plan, plan.values, error, {}, {}, {}, {}, {}};
    if (!compiler.run(base, create)) return false;
    out = std::move(plan);
    return true;
}

std::string editor_plan_json(const ApplyPlan& plan) {
    using J = json::Value;
    J steps = J::array();
    for (const auto& s : plan.steps) {
        auto fields = J::object();
        for (const auto& [key, value] : s.fields) fields.set(key, J::string(value));
        steps.a.push_back(J::object({{"id", J::string(s.id)}, {"kind", J::string(s.kind)}, {"fields", std::move(fields)}}));
    }
    return json::dump(J::object({{"version", J::integer(1)}, {"package", J::string(plan.package)},
        {"class", J::string(plan.asset_class)}, {"parent", J::string(plan.parent)}, {"rowStruct", J::string(plan.row_struct)},
        {"sourceBlake3", J::string(plan.source_blake3)}, {"steps", std::move(steps)}}), 2) + "\n";
}

}
