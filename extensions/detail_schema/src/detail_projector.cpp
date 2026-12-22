#include "vsl/ext/detail_schema/detail_projector.hpp"

#include "vsl/text/parser.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdio>
#include <sstream>

namespace vsl::ext::detail_schema {

namespace {

std::string trim_str(std::string_view sv) {
    size_t a = 0;
    while (a < sv.size() && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    size_t b = sv.size();
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    return std::string(sv.substr(a, b - a));
}

u32 child_container_of(const Model& m, const EntryRec& e) {
    if (e.tail == kNullId || e.tail >= m.tails.size()) return kNullId;
    const auto& t = m.tails[e.tail];
    if (t.kind == TailKind::Body) return t.a;
    if (t.kind == TailKind::Bare && t.a != kNullId &&
        m.values[t.a].kind == ValueKind::Container) {
        return static_cast<u32>(m.values[t.a].payload);
    }
    if (t.kind == TailKind::Typed && t.b != kNullId && t.b < m.tails.size()) {
        const auto& init = m.tails[t.b];
        if (init.kind == TailKind::Bare && init.a != kNullId &&
            m.values[init.a].kind == ValueKind::Container) {
            return static_cast<u32>(m.values[init.a].payload);
        }
        if (init.kind == TailKind::Body) return init.a;
    }
    return kNullId;
}

u32 value_of_entry(const Model& m, const EntryRec& e) {
    if (e.tail == kNullId || e.tail >= m.tails.size()) return kNullId;
    const auto& t = m.tails[e.tail];
    if (t.kind == TailKind::Bind || t.kind == TailKind::Bare) return t.a;
    if (t.kind == TailKind::Typed && t.b != kNullId && t.b < m.tails.size()) {
        const auto& init = m.tails[t.b];
        if (init.kind == TailKind::Bind || init.kind == TailKind::Bare) return init.a;
    }
    return kNullId;
}

std::string value_to_str(const Model& m, u32 vid) {
    if (vid == kNullId || vid >= m.values.size()) return {};
    const auto& v = m.values[vid];
    if (v.kind == ValueKind::String) return std::string(m.str(static_cast<u32>(v.payload)));
    if (v.kind == ValueKind::Int) return std::to_string(static_cast<i64>(v.payload));
    if (v.kind == ValueKind::Float) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.9g", std::bit_cast<double>(v.payload));
        return std::string(buf);
    }
    if (v.kind == ValueKind::Ref) return m.format_ref(static_cast<u32>(v.payload));
    return {};
}

std::optional<double> value_to_num(const Model& m, u32 vid) {
    if (vid == kNullId || vid >= m.values.size()) return std::nullopt;
    const auto& v = m.values[vid];
    if (v.kind == ValueKind::Int) return static_cast<double>(static_cast<i64>(v.payload));
    if (v.kind == ValueKind::Float) return std::bit_cast<double>(v.payload);
    if (v.kind == ValueKind::String) {
        std::string s(m.str(static_cast<u32>(v.payload)));
        char* end = nullptr;
        double d = std::strtod(s.c_str(), &end);
        if (end && static_cast<size_t>(end - s.c_str()) == s.size()) return d;
    }
    return std::nullopt;
}

std::optional<bool> value_to_bool(const Model& m, u32 vid) {
    if (vid == kNullId || vid >= m.values.size()) return std::nullopt;
    const auto& v = m.values[vid];
    if (v.kind == ValueKind::Ref) {
        std::string r = m.format_ref(static_cast<u32>(v.payload));
        if (r == "true") return true;
        if (r == "false") return false;
    }
    if (v.kind == ValueKind::Int) return static_cast<i64>(v.payload) != 0;
    return std::nullopt;
}

std::vector<std::string> value_to_str_list(const Model& m, u32 vid) {
    std::vector<std::string> out;
    if (vid == kNullId || vid >= m.values.size()) return out;
    const auto& v = m.values[vid];
    if (v.kind != ValueKind::Container) return out;
    const auto& c = m.containers[static_cast<u32>(v.payload)];
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const auto& ce = m.entries[m.chld[c.entries_off + i]];
        std::string s = value_to_str(m, value_of_entry(m, ce));
        if (!s.empty()) out.push_back(std::move(s));
    }
    return out;
}

void apply_meta_kv(DetailFieldMeta& dst, std::string_view k, const Model& m, u32 vid) {
    if (k == "display_name" || k == "DisplayName") dst.display_name = value_to_str(m, vid);
    else if (k == "category" || k == "Category") dst.category = value_to_str(m, vid);
    else if (k == "tooltip" || k == "ToolTip") dst.tooltip = value_to_str(m, vid);
    else if (k == "widget" || k == "Widget") dst.widget = value_to_str(m, vid);
    else if (k == "edit_condition" || k == "EditCondition") dst.edit_condition = value_to_str(m, vid);
    else if (k == "clamp_min" || k == "ClampMin") dst.clamp_min = value_to_num(m, vid);
    else if (k == "clamp_max" || k == "ClampMax") dst.clamp_max = value_to_num(m, vid);
    else if (k == "ui_min" || k == "UIMin") dst.ui_min = value_to_num(m, vid);
    else if (k == "ui_max" || k == "UIMax") dst.ui_max = value_to_num(m, vid);
    else if (k == "read_only" || k == "ReadOnly") dst.read_only = value_to_bool(m, vid);
    else if (k == "edit" || k == "Edit") dst.edit = value_to_bool(m, vid);
    else if (k == "edit_const" || k == "EditConst") dst.edit_const = value_to_bool(m, vid);
    else if (k == "disable_edit_on_template" || k == "DisableEditOnTemplate") dst.disable_edit_on_template = value_to_bool(m, vid);
    else if (k == "disable_edit_on_instance" || k == "DisableEditOnInstance") dst.disable_edit_on_instance = value_to_bool(m, vid);
    else if (k == "hidden" || k == "Hidden") dst.hidden = value_to_bool(m, vid);
    else if (k == "advanced" || k == "Advanced") dst.advanced = value_to_bool(m, vid);
}

void extract_inline_meta(const Model& m, const EntryRec& e, DetailFieldMeta& out) {
    for (u32 mid : m.expanded_mounts(e.mounts_off, e.mounts_cnt)) {
        const auto& mr = m.mounts[mid];
        if (mr.is_ref || mr.payload_kind != MountPayloadKind::Container) continue;
        if (mr.payload == kNullId || mr.payload >= m.containers.size()) continue;
        const auto& mc = m.containers[mr.payload];
        for (u32 j = 0; j < mc.entries_cnt; ++j) {
            const auto& me = m.entries[m.chld[mc.entries_off + j]];
            if (me.head == kNullId) continue;
            apply_meta_kv(out, m.format_ref(me.head), m, value_of_entry(m, me));
        }
    }
}

void merge_meta(DetailFieldMeta& dst, const DetailFieldMeta& src) {
    if (!src.display_name.empty()) dst.display_name = src.display_name;
    if (!src.category.empty()) dst.category = src.category;
    if (!src.tooltip.empty()) dst.tooltip = src.tooltip;
    if (!src.widget.empty()) dst.widget = src.widget;
    if (!src.edit_condition.empty()) dst.edit_condition = src.edit_condition;
    if (src.clamp_min) dst.clamp_min = src.clamp_min;
    if (src.clamp_max) dst.clamp_max = src.clamp_max;
    if (src.ui_min) dst.ui_min = src.ui_min;
    if (src.ui_max) dst.ui_max = src.ui_max;
    if (src.read_only) dst.read_only = src.read_only;
    if (src.edit) dst.edit = src.edit;
    if (src.edit_const) dst.edit_const = src.edit_const;
    if (src.disable_edit_on_template) dst.disable_edit_on_template = src.disable_edit_on_template;
    if (src.disable_edit_on_instance) dst.disable_edit_on_instance = src.disable_edit_on_instance;
    if (src.hidden) dst.hidden = src.hidden;
    if (src.advanced) dst.advanced = src.advanced;
}

void collect_instance_values(const Model& m, u32 cont_id, const std::string& prefix,
                             std::unordered_map<std::string, std::string>& out) {
    if (cont_id == kNullId || cont_id >= m.containers.size()) return;
    const auto& c = m.containers[cont_id];
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const auto& ce = m.entries[m.chld[c.entries_off + i]];
        if (ce.head == kNullId) continue;
        std::string name = m.format_ref(ce.head);
        std::string full = prefix.empty() ? name : (prefix + "." + name);
        u32 sub_c = child_container_of(m, ce);
        if (sub_c != kNullId) {
            collect_instance_values(m, sub_c, full, out);
        } else {
            out[full] = value_to_str(m, value_of_entry(m, ce));
        }
    }
}

bool is_truthy(std::string_view v) {
    if (v.empty() || v == "false" || v == "0" || v == "0.0" || v == "null") return false;
    return true;
}

bool eval_edit_condition_atom(std::string expr,
                              const std::unordered_map<std::string, std::string>& vals) {
    expr = trim_str(expr);
    if (expr.empty()) return true;
    const std::string_view ops[] = {"==", "!="};
    for (std::string_view op : ops) {
        size_t p = expr.find(op);
        if (p == std::string::npos) continue;
        std::string lhs = trim_str(expr.substr(0, p));
        std::string rhs = trim_str(expr.substr(p + op.size()));
        if (rhs.size() >= 2 && ((rhs.front() == '"' && rhs.back() == '"') ||
                                (rhs.front() == '\'' && rhs.back() == '\''))) {
            rhs = rhs.substr(1, rhs.size() - 2);
        }
        auto it = vals.find(lhs);
        std::string lv = (it != vals.end()) ? it->second : "";
        return (op == "==") ? (lv == rhs) : (lv != rhs);
    }
    bool neg = false;
    if (!expr.empty() && expr[0] == '!') {
        neg = true;
        expr = trim_str(expr.substr(1));
    }
    auto it = vals.find(expr);
    bool b = (it != vals.end()) ? is_truthy(it->second) : false;
    return neg ? !b : b;
}

bool eval_edit_condition(const std::string& cond,
                         const std::unordered_map<std::string, std::string>& vals) {
    if (cond.empty()) return true;
    size_t pos = 0;
    while (pos < cond.size()) {
        size_t bar = cond.find("||", pos);
        std::string clause = (bar == std::string::npos) ? cond.substr(pos)
                                                        : cond.substr(pos, bar - pos);
        bool all_true = true;
        size_t apos = 0;
        while (apos < clause.size()) {
            size_t amp = clause.find("&&", apos);
            std::string atom = (amp == std::string::npos) ? clause.substr(apos)
                                                          : clause.substr(apos, amp - apos);
            if (!eval_edit_condition_atom(atom, vals)) { all_true = false; break; }
            if (amp == std::string::npos) break;
            apos = amp + 2;
        }
        if (all_true) return true;
        if (bar == std::string::npos) break;
        pos = bar + 2;
    }
    return false;
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(static_cast<char>(c));
    }
    out.push_back('"');
    return out;
}

void write_field_json(std::ostringstream& oss, const DetailFieldView& f) {
    oss << "{\"name\":" << json_escape(f.name)
        << ",\"path\":" << json_escape(f.path)
        << ",\"type\":" << json_escape(f.type_name)
        << ",\"displayName\":" << json_escape(f.display_name)
        << ",\"category\":" << json_escape(f.category)
        << ",\"value\":" << json_escape(f.value)
        << ",\"enabled\":" << (f.enabled ? "true" : "false")
        << ",\"readOnly\":" << (f.read_only ? "true" : "false")
        << ",\"hidden\":" << (f.hidden ? "true" : "false")
        << ",\"advanced\":" << (f.advanced ? "true" : "false");
    if (!f.tooltip.empty()) oss << ",\"tooltip\":" << json_escape(f.tooltip);
    if (!f.widget.empty()) oss << ",\"widget\":" << json_escape(f.widget);
    if (!f.edit_condition.empty()) oss << ",\"editCondition\":" << json_escape(f.edit_condition);
    if (f.clamp_min) oss << ",\"clampMin\":" << *f.clamp_min;
    if (f.clamp_max) oss << ",\"clampMax\":" << *f.clamp_max;
    if (!f.enum_choices.empty()) {
        oss << ",\"enumValues\":[";
        for (size_t i = 0; i < f.enum_choices.size(); ++i) {
            if (i > 0) oss << ",";
            oss << "{\"name\":" << json_escape(f.enum_choices[i].first)
                << ",\"displayName\":" << json_escape(f.enum_choices[i].second) << "}";
        }
        oss << "]";
    }
    if (!f.children.empty()) {
        oss << ",\"children\":[";
        for (size_t i = 0; i < f.children.size(); ++i) {
            if (i > 0) oss << ",";
            write_field_json(oss, f.children[i]);
        }
        oss << "]";
    }
    oss << "}";
}

}  // namespace

bool DetailRegistry::load_type_schema(std::string_view vsl_src, std::string& err_out) {
    auto parsed = text::parse_text(vsl_src);
    if (parsed.diags.has_errors()) {
        err_out = parsed.diags.items.front().message;
        return false;
    }
    const Model& m = parsed.model;
    for (u32 eid : m.root_entries) {
        const auto& e = m.entries[eid];
        if (e.head == kNullId || e.tail == kNullId || m.tails[e.tail].kind != TailKind::Typed) continue;
        u32 ty = m.tails[e.tail].a;
        if (ty == kNullId || m.types[ty].kind != TypeKind::Named) continue;
        std::string kind = m.format_ref(m.types[ty].a);
        if (kind != "Class" && kind != "Struct" && kind != "Enum") continue;

        DataTypeDef td;
        td.name = m.format_ref(e.head);
        td.kind = kind;
        u32 cid = child_container_of(m, e);
        if (cid != kNullId) {
            const auto& c = m.containers[cid];
            for (u32 i = 0; i < c.entries_cnt; ++i) {
                const auto& ce = m.entries[m.chld[c.entries_off + i]];
                if (ce.head == kNullId) continue;
                std::string fname = m.format_ref(ce.head);
                if (fname == "ParentClass" || fname == "Base") {
                    td.parent_type = value_to_str(m, value_of_entry(m, ce));
                    continue;
                }
                if (kind == "Enum") {
                    DetailFieldMeta em;
                    extract_inline_meta(m, ce, em);
                    std::string disp = em.display_name.empty() ? fname : em.display_name;
                    td.enum_values.emplace_back(fname, disp);
                    continue;
                }
                DataFieldDef fd;
                fd.name = fname;
                if (ce.tail != kNullId && m.tails[ce.tail].kind == TailKind::Typed) {
                    u32 fty = m.tails[ce.tail].a;
                    if (fty != kNullId && m.types[fty].kind == TypeKind::Named) {
                        fd.type_name = m.format_ref(m.types[fty].a);
                    }
                }
                fd.default_value = value_to_str(m, value_of_entry(m, ce));
                extract_inline_meta(m, ce, fd.inline_meta);
                td.fields.push_back(std::move(fd));
            }
        }
        types_[td.name] = std::move(td);
    }
    return true;
}

bool DetailRegistry::load_detail_schema(std::string_view vsl_src, std::string& err_out) {
    auto parsed = text::parse_text(vsl_src);
    if (parsed.diags.has_errors()) {
        err_out = parsed.diags.items.front().message;
        return false;
    }
    const Model& m = parsed.model;
    for (u32 eid : m.root_entries) {
        const auto& e = m.entries[eid];
        if (e.head == kNullId || e.tail == kNullId || m.tails[e.tail].kind != TailKind::Typed) continue;
        u32 ty = m.tails[e.tail].a;
        if (ty == kNullId || m.types[ty].kind != TypeKind::Named) continue;
        if (m.format_ref(m.types[ty].a) != "DetailSchema") continue;

        DetailSchemaSpec spec;
        spec.name = m.format_ref(e.head);
        u32 cid = child_container_of(m, e);
        if (cid == kNullId) continue;
        const auto& c = m.containers[cid];
        for (u32 i = 0; i < c.entries_cnt; ++i) {
            const auto& ce = m.entries[m.chld[c.entries_off + i]];
            if (ce.head == kNullId) continue;
            std::string k = m.format_ref(ce.head);
            if (k == "TargetType") {
                spec.target_type = value_to_str(m, value_of_entry(m, ce));
                continue;
            }
            if (k == "ViewName") {
                std::string vn = value_to_str(m, value_of_entry(m, ce));
                if (!vn.empty()) spec.view_name = std::move(vn);
                continue;
            }
            if (k == "HideCategories") {
                spec.hide_categories = value_to_str_list(m, value_of_entry(m, ce));
                continue;
            }
            if (k == "AutoExpandCategories") {
                spec.auto_expand_categories = value_to_str_list(m, value_of_entry(m, ce));
                continue;
            }
            if (ce.tail != kNullId && m.tails[ce.tail].kind == TailKind::Typed) {
                u32 cty = m.tails[ce.tail].a;
                if (cty == kNullId || m.types[cty].kind != TypeKind::Named) continue;
                std::string cty_name = m.format_ref(m.types[cty].a);
                u32 sub_c = child_container_of(m, ce);
                if (sub_c == kNullId) continue;
                const auto& sc = m.containers[sub_c];
                if (cty_name == "DetailGroup") {
                    DetailGroupSpec grp;
                    for (u32 j = 0; j < sc.entries_cnt; ++j) {
                        const auto& ge = m.entries[m.chld[sc.entries_off + j]];
                        if (ge.head == kNullId) continue;
                        std::string gk = m.format_ref(ge.head);
                        u32 gv = value_of_entry(m, ge);
                        if (gk == "Title") grp.title = value_to_str(m, gv);
                        else if (gk == "Category") grp.category = value_to_str(m, gv);
                        else if (gk == "Order") {
                            if (auto n = value_to_num(m, gv)) grp.order = static_cast<i32>(*n);
                        } else if (gk == "Collapsed") {
                            if (auto b = value_to_bool(m, gv)) grp.collapsed = *b;
                        } else if (gk == "Fields") {
                            grp.fields = value_to_str_list(m, gv);
                        }
                    }
                    if (!grp.title.empty()) spec.groups.push_back(std::move(grp));
                } else if (cty_name == "DetailField") {
                    std::string fpath;
                    DetailFieldMeta fm;
                    for (u32 j = 0; j < sc.entries_cnt; ++j) {
                        const auto& fe = m.entries[m.chld[sc.entries_off + j]];
                        if (fe.head == kNullId) continue;
                        std::string fk = m.format_ref(fe.head);
                        u32 fv = value_of_entry(m, fe);
                        if (fk == "Path") fpath = value_to_str(m, fv);
                        else apply_meta_kv(fm, fk, m, fv);
                    }
                    if (!fpath.empty()) spec.field_overrides[fpath] = std::move(fm);
                }
            }
        }
        if (!spec.target_type.empty()) {
            std::string key = spec.target_type + "#" + spec.view_name;
            detail_schemas_[key] = std::move(spec);
        }
    }
    return true;
}

const DataTypeDef* DetailRegistry::find_type(std::string_view name) const {
    auto it = types_.find(std::string(name));
    return it == types_.end() ? nullptr : &it->second;
}

const DetailSchemaSpec* DetailRegistry::find_detail_schema(std::string_view target_type,
                                                           std::string_view view_name) const {
    auto it = detail_schemas_.find(std::string(target_type) + "#" + std::string(view_name));
    return it == detail_schemas_.end() ? nullptr : &it->second;
}

DetailTree DetailRegistry::project(std::string_view target_type,
                                   const Model* instance_model,
                                   const ProjectOptions& opts) const {
    DetailTree tree;
    tree.target_type = std::string(target_type);
    tree.view_name = opts.view_name;

    // 1. Collect inheritance chain (root base -> target_type), guarding against cycles
    std::vector<const DataTypeDef*> chain;
    std::unordered_set<std::string> visited;
    std::string cur(target_type);
    while (!cur.empty() && visited.insert(cur).second) {
        const auto* td = find_type(cur);
        if (!td) break;
        chain.push_back(td);
        cur = td->parent_type;
    }
    std::reverse(chain.begin(), chain.end());
    for (const auto* td : chain) tree.base_types.push_back(td->name);

    // 2. Collect live instance values (if provided) + defaults
    std::unordered_map<std::string, std::string> live_vals;
    if (instance_model) {
        for (u32 eid : instance_model->root_entries) {
            const auto& e = instance_model->entries[eid];
            u32 cid = child_container_of(*instance_model, e);
            if (cid != kNullId) {
                collect_instance_values(*instance_model, cid, "", live_vals);
            }
        }
    }

    // 3. Merge overlay DetailSchemas along inheritance chain (base -> derived)
    std::unordered_set<std::string> hidden_cats;
    std::unordered_set<std::string> auto_expand_cats;
    std::unordered_map<std::string, DetailFieldMeta> overrides;
    std::vector<DetailGroupSpec> merged_groups;
    for (const auto* td : chain) {
        if (const auto* ds = find_detail_schema(td->name, opts.view_name)) {
            for (const auto& hc : ds->hide_categories) hidden_cats.insert(hc);
            for (const auto& ac : ds->auto_expand_categories) auto_expand_cats.insert(ac);
            for (const auto& [fp, fm] : ds->field_overrides) merge_meta(overrides[fp], fm);
            for (const auto& g : ds->groups) merged_groups.push_back(g);
        }
    }

    // 4. Build merged fields (with defaults seeded into live_vals for EditCondition evaluation)
    std::vector<DataFieldDef> merged_fields;
    std::unordered_map<std::string, size_t> field_idx;
    for (const auto* td : chain) {
        for (const auto& f : td->fields) {
            if (auto it = field_idx.find(f.name); it != field_idx.end()) {
                merged_fields[it->second] = f;
            } else {
                field_idx[f.name] = merged_fields.size();
                merged_fields.push_back(f);
            }
            if (!f.default_value.empty() && live_vals.find(f.name) == live_vals.end()) {
                live_vals[f.name] = f.default_value;
            }
        }
    }

    auto build_field = [&](auto&& self, const DataFieldDef& fd, const std::string& prefix,
                           int depth) -> DetailFieldView {
        DetailFieldView fv;
        fv.name = fd.name;
        fv.path = prefix.empty() ? fd.name : (prefix + "." + fd.name);
        fv.type_name = fd.type_name;
        fv.default_value = fd.default_value;
        if (auto vit = live_vals.find(fv.path); vit != live_vals.end()) {
            fv.value = vit->second;
        } else {
            fv.value = fd.default_value;
        }

        DetailFieldMeta meta = fd.inline_meta;
        if (auto oit = overrides.find(fv.path); oit != overrides.end()) {
            merge_meta(meta, oit->second);
        }
        fv.display_name = meta.display_name.empty() ? fd.name : meta.display_name;
        fv.category = meta.category;
        fv.tooltip = meta.tooltip;
        fv.widget = meta.widget;
        fv.edit_condition = meta.edit_condition;
        fv.clamp_min = meta.clamp_min;
        fv.clamp_max = meta.clamp_max;
        fv.advanced = meta.advanced.value_or(false);
        fv.hidden = meta.hidden.value_or(false) ||
                    (!fv.category.empty() && hidden_cats.count(fv.category) > 0);
        fv.enabled = eval_edit_condition(fv.edit_condition, live_vals);

        bool ro = meta.read_only.value_or(false) || meta.edit_const.value_or(false) ||
                  (meta.edit.has_value() && !*meta.edit);
        if (opts.is_template_context && meta.disable_edit_on_template.value_or(false)) ro = true;
        if (!opts.is_template_context && meta.disable_edit_on_instance.value_or(false)) ro = true;
        fv.read_only = ro;

        if (const auto* ftd = find_type(fd.type_name)) {
            if (ftd->kind == "Enum") {
                fv.enum_choices = ftd->enum_values;
            } else if (ftd->kind == "Struct" && depth < opts.max_struct_depth) {
                for (const auto& sf : ftd->fields) {
                    fv.children.push_back(self(self, sf, fv.path, depth + 1));
                }
            }
        }
        return fv;
    };

    std::vector<DetailFieldView> all_fields;
    std::unordered_map<std::string, DetailFieldView> by_path;
    auto index_paths = [&](auto&& self, const DetailFieldView& fv) -> void {
        by_path[fv.path] = fv;
        for (const auto& ch : fv.children) self(self, ch);
    };
    for (const auto& fd : merged_fields) {
        DetailFieldView fv = build_field(build_field, fd, "", 0);
        index_paths(index_paths, fv);
        all_fields.push_back(std::move(fv));
    }

    // 5. Assign fields into DetailGroups (if declared in DetailSchema) + ungrouped remainder
    std::unordered_set<std::string> grouped_paths;
    std::sort(merged_groups.begin(), merged_groups.end(),
              [](const DetailGroupSpec& a, const DetailGroupSpec& b) { return a.order < b.order; });
    for (const auto& gs : merged_groups) {
        DetailGroupView gv;
        gv.title = gs.title;
        gv.category = gs.category;
        gv.order = gs.order;
        gv.collapsed = auto_expand_cats.count(gs.category) ? false : gs.collapsed;
        for (const auto& fp : gs.fields) {
            if (auto it = by_path.find(fp); it != by_path.end()) {
                gv.fields.push_back(it->second);
                grouped_paths.insert(fp);
            }
        }
        tree.groups.push_back(std::move(gv));
    }
    for (auto& fv : all_fields) {
        if (grouped_paths.count(fv.path) == 0) {
            tree.ungrouped_fields.push_back(std::move(fv));
        }
    }
    return tree;
}

std::string detail_tree_to_json(const DetailTree& tree) {
    std::ostringstream oss;
    oss << "{\"targetType\":" << json_escape(tree.target_type)
        << ",\"viewName\":" << json_escape(tree.view_name)
        << ",\"baseTypes\":[";
    for (size_t i = 0; i < tree.base_types.size(); ++i) {
        if (i > 0) oss << ",";
        oss << json_escape(tree.base_types[i]);
    }
    oss << "],\"groups\":[";
    for (size_t i = 0; i < tree.groups.size(); ++i) {
        if (i > 0) oss << ",";
        const auto& g = tree.groups[i];
        oss << "{\"title\":" << json_escape(g.title)
            << ",\"category\":" << json_escape(g.category)
            << ",\"order\":" << g.order
            << ",\"collapsed\":" << (g.collapsed ? "true" : "false")
            << ",\"fields\":[";
        for (size_t j = 0; j < g.fields.size(); ++j) {
            if (j > 0) oss << ",";
            write_field_json(oss, g.fields[j]);
        }
        oss << "]}";
    }
    oss << "],\"fields\":[";
    for (size_t i = 0; i < tree.ungrouped_fields.size(); ++i) {
        if (i > 0) oss << ",";
        write_field_json(oss, tree.ungrouped_fields[i]);
    }
    oss << "]}";
    return oss.str();
}

}  // namespace vsl::ext::detail_schema
