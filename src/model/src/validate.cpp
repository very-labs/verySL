#include "vsl/model/validate.hpp"

#include <array>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace vsl {
namespace {

struct Checker {
    const Model& m;
    ValidateLimits limits;
    ValidateReport report;
    enum class Visit : u8 { Unseen, Declaration, Active, Done };
    std::vector<Visit> entries, containers, tails, mounts, types;

    bool fail(const char* what, u32 id = kNullId) {
        report.ok = false;
        report.error = what;
        if (id != kNullId) {
            report.error += " (id ";
            report.error += std::to_string(id);
            report.error += ")";
        }
        return false;
    }

    bool range_ok(u32 off, u32 cnt) const {
        return cnt == 0 || (off <= m.chld.size() && cnt <= m.chld.size() - off);
    }

    bool charge(u32 depth) {
        if (++report.visited > limits.max_nodes) return fail("node budget exceeded");
        if (depth > report.deepest) report.deepest = depth;
        if (depth > limits.max_depth) return fail("maximum depth exceeded");
        return true;
    }

    /// Every id stored in a record must address the arena it belongs to. This is the
    /// cheap pass: it never follows a link, so it cannot loop.
    bool check_ranges() {
        const auto check_mounts = [&](u32 off, u32 cnt, const char* what) -> bool {
            if (!range_ok(off, cnt)) return fail(what);
            for (u32 i = 0; i < cnt; ++i) {
                if (!m.chld[off + i] || m.chld[off + i] >= m.mounts.size()) return fail(what);
            }
            return true;
        };

        for (size_t i = 0; i < m.entries.size(); ++i) {
            const auto& e = m.entries[i];
            const u32 id = static_cast<u32>(i);
            if (e.head != kNullId && e.head >= m.refs.size()) return fail("entry.head", id);
            if (!range_ok(e.typeargs_off, e.typeargs_cnt)) return fail("entry.typeargs", id);
            for (u32 k = 0; k < e.typeargs_cnt; ++k) {
                if (m.chld[e.typeargs_off + k] >= m.types.size()) {
                    return fail("entry.typearg id", id);
                }
            }
            if (e.params != kNullId && e.params >= m.containers.size())
                return fail("entry.params", id);
            if (e.tail != kNullId && e.tail >= m.tails.size()) return fail("entry.tail", id);
            if (!check_mounts(e.mounts_off, e.mounts_cnt, "entry.mounts")) return false;
            if (e.span != kNullId && e.span >= m.spans.size()) return fail("entry.span", id);
        }
        for (size_t i = 0; i < m.refs.size(); ++i) {
            const auto& r = m.refs[i];
            const u32 id = static_cast<u32>(i);
            if (!range_ok(r.parts_off, r.parts_cnt)) return fail("ref.parts", id);
            for (u32 k = 0; k < r.parts_cnt; ++k) {
                if (m.chld[r.parts_off + k] >= m.parts.size()) return fail("ref.part id", id);
            }
            if (r.span != kNullId && r.span >= m.spans.size()) return fail("ref.span", id);
        }
        for (size_t i = 0; i < m.parts.size(); ++i) {
            if (m.parts[i].ordinal != kNoOrdinal && (m.parts[i].name || m.parts[i].quoted))
                return fail("named ordinal is not a list index", static_cast<u32>(i));
            if (m.parts[i].name != kNullId && m.parts[i].name >= m.strings.size())
                return fail("part.name", static_cast<u32>(i));
        }
        for (size_t i = 0; i < m.types.size(); ++i) {
            const auto& t = m.types[i];
            const u32 id = static_cast<u32>(i);
            switch (t.kind) {
                case TypeKind::Named:
                    if (t.a != kNullId && t.a >= m.refs.size()) return fail("type.ref", id);
                    break;
                case TypeKind::Seq:
                    if (t.a != kNullId && t.a >= m.types.size()) return fail("type.elem", id);
                    break;
                case TypeKind::Apply:
                    if (t.a != kNullId && t.a >= m.types.size()) return fail("type.base", id);
                    if (!range_ok(t.b, t.c)) return fail("type.args", id);
                    for (u32 k = 0; k < t.c; ++k) {
                        if (m.chld[t.b + k] >= m.types.size()) return fail("type.arg id", id);
                    }
                    break;
                case TypeKind::Columns:
                    if (t.a != kNullId && t.a >= m.types.size()) return fail("type.row", id);
                    if (!range_ok(t.b, t.c)) return fail("type.columns", id);
                    for (u32 k = 0; k < t.c; ++k) {
                        if (m.chld[t.b + k] >= m.strings.size()) {
                            return fail("type.column id", id);
                        }
                    }
                    break;
                case TypeKind::Function:
                    if (!range_ok(t.a, t.b)) return fail("type.params", id);
                    for (u32 k = 0; k < t.b; ++k) {
                        if (m.chld[t.a + k] >= m.types.size()) return fail("type.param id", id);
                    }
                    if (t.c != kNullId && t.c >= m.types.size()) return fail("type.return", id);
                    break;
            }
            if (t.span != kNullId && t.span >= m.spans.size()) return fail("type.span", id);
        }
        for (size_t i = 0; i < m.containers.size(); ++i) {
            const auto& c = m.containers[i];
            const u32 id = static_cast<u32>(i);
            if (!range_ok(c.entries_off, c.entries_cnt)) return fail("container.entries", id);
            for (u32 k = 0; k < c.entries_cnt; ++k) {
                if (m.chld[c.entries_off + k] >= m.entries.size()) {
                    return fail("container.entry id", id);
                }
            }
            if (c.span != kNullId && c.span >= m.spans.size()) return fail("container.span", id);
        }
        for (size_t i = 0; i < m.tails.size(); ++i) {
            const auto& t = m.tails[i];
            const u32 id = static_cast<u32>(i);
            switch (t.kind) {
                case TailKind::Typed:
                    if (t.a != kNullId && t.a >= m.types.size()) return fail("tail.type", id);
                    if (t.b != kNullId && t.b >= m.tails.size()) return fail("tail.init", id);
                    break;
                case TailKind::Body:
                    if (t.a != kNullId && t.a >= m.containers.size()) return fail("tail.body", id);
                    break;
                case TailKind::InOut:
                    if (t.a != kNullId && t.a >= m.refs.size()) return fail("tail.ref", id);
                    break;
                case TailKind::Out:
                    if (!range_ok(t.a, t.b)) return fail("tail.out.targets", id);
                    for (u32 k = 0; k < t.b; ++k) {
                        if (m.chld[t.a + k] >= m.refs.size()) return fail("tail.out.target id", id);
                    }
                    if (t.c != kNullId && t.c >= m.containers.size()) {
                        return fail("tail.out.container", id);
                    }
                    break;
                case TailKind::Bind:
                case TailKind::In:
                case TailKind::Bare:
                    if (t.a != kNullId && t.a >= m.values.size()) return fail("tail.value", id);
                    break;
            }
            if (t.span != kNullId && t.span >= m.spans.size()) return fail("tail.span", id);
        }
        for (u32 id = 1; id < m.data_refs.size(); ++id) {
            const auto& d = m.data_refs[id];
            if (d.locator >= m.strings.size() || d.digest_algo >= m.strings.size() || d.digest_hex >= m.strings.size())
                return fail("data_ref.string", id);
            if (d.params && (d.params >= m.containers.size() || m.containers[d.params].kind != ContainerKind::Paren))
                return fail("data_ref.params", id);
            if (d.span && d.span >= m.spans.size()) return fail("data_ref.span", id);
        }
        for (size_t i = 0; i < m.values.size(); ++i) {
            const auto& v = m.values[i];
            const u32 idx = static_cast<u32>(i);
            if (v.span != kNullId && v.span >= m.spans.size()) return fail("value.span", idx);
            if (v.kind == ValueKind::DataRef && (!v.payload || v.payload >= m.data_refs.size()))
                return fail("value.data_ref", idx);
            if (v.payload == 0) continue;
            const u32 id = static_cast<u32>(v.payload);
            if (v.kind == ValueKind::String && id >= m.strings.size())
                return fail("value.string", idx);
            if (v.kind == ValueKind::Container && id >= m.containers.size())
                return fail("value.container", idx);
            if ((v.kind == ValueKind::Ref || v.kind == ValueKind::Eval) && id >= m.refs.size())
                return fail("value.ref", idx);
            if (v.kind == ValueKind::Mount && id >= m.mounts.size())
                return fail("value.mount", idx);
            if (v.kind == ValueKind::Entry && id >= m.entries.size())
                return fail("value.entry", idx);
        }
        for (size_t i = 0; i < m.mounts.size(); ++i) {
            const auto& mt = m.mounts[i];
            const u32 id = static_cast<u32>(i);
            if (mt.path != kNullId && mt.path >= m.refs.size()) return fail("mount.path", id);
            if (mt.is_ref && (!mt.path || mt.payload_kind != MountPayloadKind::None || mt.payload))
                return fail("metadata reference", id);
            if (mt.payload_kind == MountPayloadKind::Container &&
                mt.payload >= m.containers.size())
                return fail("mount.container", id);
            if (mt.payload_kind == MountPayloadKind::Value && mt.payload >= m.values.size())
                return fail("mount.value", id);
            if (mt.payload_kind == MountPayloadKind::Mount && mt.payload >= m.mounts.size())
                return fail("mount.mount", id);
            if (mt.span != kNullId && mt.span >= m.spans.size()) return fail("mount.span", id);
        }
        if (m.package_ref != kNullId && m.package_ref >= m.refs.size()) return fail("package ref");
        if (!m.metadata_decls.empty()) {
            entries.resize(m.entries.size());
            for (u32 id : m.metadata_decls) {
                if (!id || id >= entries.size() || entries[id] == Visit::Declaration) return fail("metadata id", id);
                entries[id] = Visit::Declaration;
                const auto& e = m.entries[id];
                if (!e.head || e.params || e.typeargs_cnt || e.tail || !e.mounts_cnt ||
                    m.refs[e.head].scope != RefScope::None || m.refs[e.head].parts_cnt != 1 ||
                    m.parts[m.chld[m.refs[e.head].parts_off]].ordinal != kNoOrdinal)
                    return fail("metadata declaration", id);
            }
            for (u32 id : m.root_entries)
                if (id < entries.size() && entries[id] == Visit::Declaration) return fail("metadata in roots", id);
        }
        if (!check_mounts(m.package_mounts_off, m.package_mounts_cnt, "package.mounts"))
            return false;
        for (size_t i = 0; i < m.usings.size(); ++i) {
            if (m.usings[i].ref != kNullId && m.usings[i].ref >= m.refs.size()) {
                return fail("using ref", static_cast<u32>(i));
            }
            if (!check_mounts(m.usings[i].mounts_off, m.usings[i].mounts_cnt, "using.mounts")) {
                return false;
            }
        }
        for (size_t i = 0; i < m.spans.size(); ++i) {
            if (!m.files.empty() && m.spans[i].file >= m.files.size())
                return fail("span.file", static_cast<u32>(i));
        }
        return true;
    }

    bool walk_type(u32 tid, u32 depth) {
        if (tid == kNullId) return true;
        if (tid >= m.types.size()) return fail("walk.type", tid);
        if (types[tid] == Visit::Active) return fail("cycle through type", tid);
        if (types[tid] == Visit::Done) return true;
        if (!charge(depth)) return false;

        types[tid] = Visit::Active;
        const auto& t = m.types[tid];
        bool ok = true;
        switch (t.kind) {
            case TypeKind::Named:
                break;
            case TypeKind::Seq:
            case TypeKind::Columns:
                ok = walk_type(t.a, depth + 1);
                break;
            case TypeKind::Apply:
                ok = walk_type(t.a, depth + 1);
                for (u32 i = 0; ok && i < t.c; ++i) {
                    ok = walk_type(m.chld[t.b + i], depth + 1);
                }
                break;
            case TypeKind::Function:
                for (u32 i = 0; ok && i < t.b; ++i) {
                    ok = walk_type(m.chld[t.a + i], depth + 1);
                }
                if (ok) ok = walk_type(t.c, depth + 1);
                break;
        }
        types[tid] = ok ? Visit::Done : Visit::Unseen;
        return ok;
    }

    bool walk_value(u32 vid, u32 depth) {
        if (vid == kNullId) return true;
        if (vid >= m.values.size()) return fail("walk.value", vid);
        const auto& v = m.values[vid];
        if (v.kind == ValueKind::Container)
            return walk_container(static_cast<u32>(v.payload), depth);
        if (v.kind == ValueKind::DataRef)
            return walk_container(m.data_refs[v.payload].params, depth);
        if (v.kind == ValueKind::Entry)
            return walk_entry(static_cast<u32>(v.payload), depth + 1);
        if (v.kind == ValueKind::Mount)
            return walk_mount(static_cast<u32>(v.payload), depth + 1);
        return true;
    }

    bool walk_mount(u32 mid, u32 depth) {
        if (mid == kNullId) return true;
        if (mid >= m.mounts.size()) return fail("walk.mount", mid);
        if (mounts[mid] == Visit::Active) return fail("cycle through mount", mid);
        if (mounts[mid] == Visit::Done) return true;
        if (!charge(depth)) return false;

        mounts[mid] = Visit::Active;
        const auto& mt = m.mounts[mid];
        bool ok = true;
        switch (mt.payload_kind) {
            case MountPayloadKind::None:
                break;
            case MountPayloadKind::Value:
                ok = walk_value(mt.payload, depth + 1);
                break;
            case MountPayloadKind::Container:
                ok = walk_container(mt.payload, depth + 1);
                break;
            case MountPayloadKind::Mount:
                ok = walk_mount(mt.payload, depth + 1);
                break;
        }
        mounts[mid] = ok ? Visit::Done : Visit::Unseen;
        return ok;
    }

    bool check_members(std::span<const u32> ids) {
        if (ids.size() <= 8) {
            std::array<std::string_view, 8> small;
            size_t n = 0;
            for (u32 id : ids) {
                if (!id || id >= m.entries.size()) return fail("invalid member", id);
                const auto name = m.ref_simple_name(m.entries[id].head);
                if (!name) break;
                for (size_t i = 0; i < n; ++i)
                    if (small[i] == *name) return fail("duplicate object member", id);
                small[n++] = *name;
            }
            if (n == ids.size()) return true;
        }
        std::unordered_set<std::string> seen;
        seen.reserve(ids.size());
        for (u32 id : ids) {
            if (!id || id >= m.entries.size()) return fail("invalid member", id);
            const auto h = m.entries[id].head;
            if (!h || !m.refs[h].parts_cnt) return fail("anonymous object member", id);
            const auto& r = m.refs[h];
            if (r.parts_cnt == 1 && m.parts[m.chld[r.parts_off]].ordinal != kNoOrdinal)
                return fail("index in object", id);
            if (ids.size() > 1 && !seen.insert(m.format_ref(h)).second) return fail("duplicate object member", id);
        }
        return true;
    }

    bool walk_container(u32 cid, u32 depth) {
        if (cid == kNullId) return true;
        if (cid >= m.containers.size()) return fail("walk.container", cid);
        if (containers[cid] == Visit::Active) return fail("cycle through container", cid);
        if (containers[cid] == Visit::Done) return true;
        if (!charge(depth)) return false;

        containers[cid] = Visit::Active;
        const auto& c = m.containers[cid];
        if (c.kind == ContainerKind::Brace && !check_members(m.container_entries(cid))) return false;
        bool ok = true;
        for (u32 i = 0; ok && i < c.entries_cnt; ++i) {
            ok = walk_entry(m.chld[c.entries_off + i], depth + 1);
        }
        containers[cid] = ok ? Visit::Done : Visit::Unseen;
        return ok;
    }

    bool walk_tail(u32 tid, u32 depth) {
        if (tid == kNullId) return true;
        if (tid >= m.tails.size()) return fail("walk.tail", tid);
        if (tails[tid] == Visit::Active) return fail("cycle through tail", tid);
        if (tails[tid] == Visit::Done) return true;
        if (!charge(depth)) return false;

        tails[tid] = Visit::Active;
        const auto& t = m.tails[tid];
        bool ok = true;
        switch (t.kind) {
            case TailKind::Typed:
                ok = walk_type(t.a, depth + 1) && walk_tail(t.b, depth + 1);
                break;
            case TailKind::Body:
                ok = walk_container(t.a, depth);
                break;
            case TailKind::Out:
                ok = walk_container(t.c, depth);
                break;
            case TailKind::InOut:
                break;
            case TailKind::Bind:
            case TailKind::In:
            case TailKind::Bare:
                ok = walk_value(t.a, depth);
                break;
        }
        tails[tid] = ok ? Visit::Done : Visit::Unseen;
        return ok;
    }

    bool walk_entry(u32 eid, u32 depth) {
        if (eid == kNullId) return true;
        if (eid >= m.entries.size()) return fail("walk.entry", eid);
        if (entries[eid] == Visit::Active) return fail("cycle through entry", eid);
        if (entries[eid] == Visit::Done) return true;
        if (!charge(depth)) return false;

        entries[eid] = Visit::Active;
        const auto& e = m.entries[eid];
        bool ok = walk_container(e.params, depth + 1) && walk_tail(e.tail, depth);
        for (u32 i = 0; ok && i < e.typeargs_cnt; ++i) {
            ok = walk_type(m.chld[e.typeargs_off + i], depth + 1);
        }
        for (u32 i = 0; ok && i < e.mounts_cnt; ++i) {
            ok = walk_mount(m.chld[e.mounts_off + i], depth + 1);
        }
        entries[eid] = ok ? Visit::Done : Visit::Unseen;
        return ok;
    }

    ValidateReport run() {
        if (!check_ranges()) return report;
        if (!limits.fragment_roots && !check_members(m.root_entries)) return report;
        entries.resize(m.entries.size());
        containers.resize(m.containers.size());
        tails.resize(m.tails.size());
        if (m.mounts.size() > 1) mounts.resize(m.mounts.size());
        if (m.types.size() > 1) types.resize(m.types.size());
        for (u32 id : m.metadata_decls) if (!walk_entry(id, 0)) return report;
        for (u32 i = 0; i < m.package_mounts_cnt; ++i) {
            if (!walk_mount(m.chld[m.package_mounts_off + i], 0)) return report;
        }
        for (const auto& u : m.usings) {
            for (u32 i = 0; i < u.mounts_cnt; ++i) {
                if (!walk_mount(m.chld[u.mounts_off + i], 0)) return report;
            }
        }
        for (u32 id : m.root_entries) {
            if (!walk_entry(id, 0)) return report;
        }
        if (limits.check_all_records) {
            for (u32 id = 1; id < m.entries.size(); ++id) {
                if (!walk_entry(id, 0)) return report;
            }
            for (u32 id = 1; id < m.containers.size(); ++id) {
                if (!walk_container(id, 0)) return report;
            }
            for (u32 id = 1; id < m.tails.size(); ++id) {
                if (!walk_tail(id, 0)) return report;
            }
            for (u32 id = 1; id < m.types.size(); ++id) {
                if (!walk_type(id, 0)) return report;
            }
            for (u32 id = 1; id < m.mounts.size(); ++id) {
                if (!walk_mount(id, 0)) return report;
            }
        }
        return report;
    }
};

}  // namespace

ValidateReport validate(const Model& m, ValidateLimits limits) {
    Checker c{m, limits, {}, {}, {}, {}, {}, {}};
    return c.run();
}

bool validate(const Model& m, std::string* error, ValidateLimits limits) {
    const ValidateReport r = validate(m, limits);
    if (error != nullptr) *error = r.error;
    return r.ok;
}

}  // namespace vsl
