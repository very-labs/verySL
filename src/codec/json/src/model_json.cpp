#include "vsl/json/model_json.hpp"
#include "vsl/model/validate.hpp"

#include <bit>
#include <cstring>

namespace vsl::json {

namespace {

const char* scope_name(RefScope s) {
    switch (s) {
        case RefScope::None: return "none";
        case RefScope::Abs: return "abs";
        case RefScope::Self: return "self";
        case RefScope::Outer: return "outer";
        case RefScope::RelSelf: return "relself";
        case RefScope::RelParent: return "relparent";
    }
    return "none";
}

bool parse_scope(std::string_view s, RefScope& out) {
    if (s == "none") { out = RefScope::None; return true; }
    if (s == "abs") { out = RefScope::Abs; return true; }
    if (s == "self") { out = RefScope::Self; return true; }
    if (s == "outer") { out = RefScope::Outer; return true; }
    if (s == "relself") { out = RefScope::RelSelf; return true; }
    if (s == "relparent") { out = RefScope::RelParent; return true; }
    return false;
}

const char* sep_name(PartSep s) {
    switch (s) {
        case PartSep::First: return "first";
        case PartSep::Slash: return "slash";
        case PartSep::Dot: return "dot";
    }
    return "first";
}

bool parse_sep(std::string_view s, PartSep& out) {
    if (s == "first") { out = PartSep::First; return true; }
    if (s == "slash") { out = PartSep::Slash; return true; }
    if (s == "dot") { out = PartSep::Dot; return true; }
    return false;
}

const char* ckind_name(ContainerKind k) {
    switch (k) {
        case ContainerKind::Brace: return "brace";
        case ContainerKind::Bracket: return "bracket";
        case ContainerKind::Paren: return "paren";
    }
    return "brace";
}

bool parse_ckind(std::string_view s, ContainerKind& out) {
    if (s == "brace") { out = ContainerKind::Brace; return true; }
    if (s == "bracket") { out = ContainerKind::Bracket; return true; }
    if (s == "paren") { out = ContainerKind::Paren; return true; }
    return false;
}

const char* crole_name(ContainerRole r) {
    switch (r) {
        case ContainerRole::Block: return "block";
        case ContainerRole::Object: return "object";
        case ContainerRole::List: return "list";
        case ContainerRole::Params: return "params";
        case ContainerRole::Bag: return "bag";
    }
    return "block";
}

bool parse_crole(std::string_view s, ContainerRole& out) {
    if (s == "block") { out = ContainerRole::Block; return true; }
    if (s == "object") { out = ContainerRole::Object; return true; }
    if (s == "list") { out = ContainerRole::List; return true; }
    if (s == "params") { out = ContainerRole::Params; return true; }
    if (s == "bag") { out = ContainerRole::Bag; return true; }
    return false;
}

const char* tkind_name(TailKind k) {
    switch (k) {
        case TailKind::Bare: return "bare";
        case TailKind::Typed: return "typed";
        case TailKind::Bind: return "bind";
        case TailKind::In: return "in";
        case TailKind::Out: return "out";
        case TailKind::InOut: return "inout";
        case TailKind::Body: return "body";
    }
    return "bare";
}

bool parse_tkind(std::string_view s, TailKind& out) {
    if (s == "bare") { out = TailKind::Bare; return true; }
    if (s == "typed") { out = TailKind::Typed; return true; }
    if (s == "bind") { out = TailKind::Bind; return true; }
    if (s == "in") { out = TailKind::In; return true; }
    if (s == "out") { out = TailKind::Out; return true; }
    if (s == "inout") { out = TailKind::InOut; return true; }
    if (s == "body") { out = TailKind::Body; return true; }
    return false;
}

const char* tykind_name(TypeKind k) {
    switch (k) {
        case TypeKind::Named: return "named";
        case TypeKind::Seq: return "seq";
        case TypeKind::Apply: return "apply";
        case TypeKind::Columns: return "columns";
        case TypeKind::Function: return "function";
    }
    return "named";
}

bool parse_tykind(std::string_view s, TypeKind& out) {
    if (s == "named") { out = TypeKind::Named; return true; }
    if (s == "seq") { out = TypeKind::Seq; return true; }
    if (s == "apply") { out = TypeKind::Apply; return true; }
    if (s == "columns") { out = TypeKind::Columns; return true; }
    if (s == "function") { out = TypeKind::Function; return true; }
    return false;
}

const char* vkind_name(ValueKind k) {
    switch (k) {
        case ValueKind::Null: return "null";
        case ValueKind::Int: return "int";
        case ValueKind::Float: return "float";
        case ValueKind::NaN: return "nan";
        case ValueKind::Inf: return "inf";
        case ValueKind::NegInf: return "neginf";
        case ValueKind::String: return "string";
        case ValueKind::DataRef: return "dataref";
        case ValueKind::Ref: return "ref";
        case ValueKind::Eval: return "eval";
        case ValueKind::Container: return "container";
        case ValueKind::Mount: return "mount";
        case ValueKind::Entry: return "entry";
    }
    return "null";
}

bool parse_vkind(std::string_view s, ValueKind& out) {
    if (s == "null") { out = ValueKind::Null; return true; }
    if (s == "int") { out = ValueKind::Int; return true; }
    if (s == "float") { out = ValueKind::Float; return true; }
    if (s == "nan") { out = ValueKind::NaN; return true; }
    if (s == "inf") { out = ValueKind::Inf; return true; }
    if (s == "neginf") { out = ValueKind::NegInf; return true; }
    if (s == "string") { out = ValueKind::String; return true; }
    if (s == "dataref") { out = ValueKind::DataRef; return true; }
    if (s == "ref") { out = ValueKind::Ref; return true; }
    if (s == "eval") { out = ValueKind::Eval; return true; }
    if (s == "container") { out = ValueKind::Container; return true; }
    if (s == "mount") { out = ValueKind::Mount; return true; }
    if (s == "entry") { out = ValueKind::Entry; return true; }
    return false;
}

const char* mpayload_name(MountPayloadKind k) {
    switch (k) {
        case MountPayloadKind::None: return "none";
        case MountPayloadKind::Value: return "value";
        case MountPayloadKind::Container: return "container";
        case MountPayloadKind::Mount: return "mount";
    }
    return "none";
}

bool parse_mpayload(std::string_view s, MountPayloadKind& out) {
    if (s == "none") { out = MountPayloadKind::None; return true; }
    if (s == "value") { out = MountPayloadKind::Value; return true; }
    if (s == "container") { out = MountPayloadKind::Container; return true; }
    if (s == "mount") { out = MountPayloadKind::Mount; return true; }
    return false;
}

// ---------------------------------------------------------------------------
// Encoder
// ---------------------------------------------------------------------------

Value enc_ref(const Model& m, u32 id);
Value enc_type(const Model& m, u32 id);
Value enc_value(const Model& m, u32 id);
Value enc_mount(const Model& m, u32 id);
Value enc_tail(const Model& m, u32 id);
Value enc_container(const Model& m, u32 id);
Value enc_entry(const Model& m, u32 id);

Value enc_ref(const Model& m, u32 id) {
    if (id == kNullId || id >= m.refs.size()) return Value::null();
    const auto& r = m.refs[id];
    Value v = Value::object();
    v.set("scope", Value::string(scope_name(r.scope)));
    v.set("up", Value::integer(r.up_levels));
    Array parts;
    for (u32 i = 0; i < r.parts_cnt; ++i) {
        const auto& p = m.parts[m.chld[r.parts_off + i]];
        Value pv = Value::object();
        pv.set("sep", Value::string(sep_name(p.sep)));
        pv.set("quoted", Value::boolean(p.quoted));
        pv.set("name", Value::string(std::string(m.str(p.name))));
        pv.set("ord", p.ordinal == kNoOrdinal ? Value::null() : Value::integer(p.ordinal));
        parts.push_back(std::move(pv));
    }
    v.set("parts", Value::array(std::move(parts)));
    return v;
}

Value enc_type(const Model& m, u32 id) {
    if (id == kNullId || id >= m.types.size()) return Value::null();
    const auto& t = m.types[id];
    Value v = Value::object();
    v.set("k", Value::string(tykind_name(t.kind)));
    switch (t.kind) {
        case TypeKind::Named:
            v.set("a", enc_ref(m, t.a));
            break;
        case TypeKind::Seq:
            v.set("a", enc_type(m, t.a));
            v.set("n", Value::integer(t.b));
            break;
        case TypeKind::Apply: {
            v.set("a", enc_type(m, t.a));
            Array args;
            for (u32 i = 0; i < t.c; ++i) args.push_back(enc_type(m, m.chld[t.b + i]));
            v.set("args", Value::array(std::move(args)));
            break;
        }
        case TypeKind::Columns: {
            v.set("a", enc_type(m, t.a));
            Array names;
            for (u32 i = 0; i < t.c; ++i) {
                names.push_back(Value::string(std::string(m.str(m.chld[t.b + i]))));
            }
            v.set("names", Value::array(std::move(names)));
            break;
        }
        case TypeKind::Function: {
            Array params;
            for (u32 i = 0; i < t.b; ++i) params.push_back(enc_type(m, m.chld[t.a + i]));
            v.set("params", Value::array(std::move(params)));
            v.set("ret", enc_type(m, t.c));
            break;
        }
    }
    return v;
}

Value enc_value(const Model& m, u32 id) {
    if (id == kNullId || id >= m.values.size()) return Value::null();
    const auto& v = m.values[id];
    Value out = Value::object();
    out.set("k", Value::string(vkind_name(v.kind)));
    switch (v.kind) {
        case ValueKind::Null:
        case ValueKind::NaN:
        case ValueKind::Inf:
        case ValueKind::NegInf:
            break;
        case ValueKind::Int:
            out.set("v", Value::integer(static_cast<i64>(v.payload)));
            break;
        case ValueKind::Float:
            out.set("v", Value::number(std::bit_cast<double>(v.payload)));
            break;
        case ValueKind::String:
            out.set("v", Value::string(std::string(m.str(static_cast<u32>(v.payload)))));
            break;
        case ValueKind::DataRef: {
            const u32 dr_id = static_cast<u32>(v.payload);
            if (dr_id != kNullId && dr_id < m.data_refs.size()) {
                const auto& d = m.data_refs[dr_id];
                Value obj = Value::object();
                obj.set("locator", Value::string(std::string(m.str(d.locator))));
                if (d.params) obj.set("params", enc_container(m, d.params));
                if (d.digest_algo) obj.set("algo", Value::string(std::string(m.str(d.digest_algo))));
                if (d.digest_hex) obj.set("digest", Value::string(std::string(m.str(d.digest_hex))));
                out.set("v", std::move(obj));
            }
            break;
        }
        case ValueKind::Ref:
        case ValueKind::Eval:
            out.set("v", enc_ref(m, static_cast<u32>(v.payload)));
            break;
        case ValueKind::Container:
            out.set("v", enc_container(m, static_cast<u32>(v.payload)));
            break;
        case ValueKind::Mount:
            out.set("v", enc_mount(m, static_cast<u32>(v.payload)));
            break;
        case ValueKind::Entry:
            out.set("v", enc_entry(m, static_cast<u32>(v.payload)));
            break;
    }
    return out;
}

Value enc_mount(const Model& m, u32 id) {
    if (id == kNullId || id >= m.mounts.size()) return Value::null();
    const auto& mr = m.mounts[id];
    Value out = Value::object();
    out.set("is_ref", Value::boolean(mr.is_ref));
    out.set("pk", Value::string(mpayload_name(mr.payload_kind)));
    out.set("path", enc_ref(m, mr.path));
    switch (mr.payload_kind) {
        case MountPayloadKind::None: break;
        case MountPayloadKind::Value: out.set("payload", enc_value(m, mr.payload)); break;
        case MountPayloadKind::Container: out.set("payload", enc_container(m, mr.payload)); break;
        case MountPayloadKind::Mount: out.set("payload", enc_mount(m, mr.payload)); break;
    }
    return out;
}

Value enc_tail(const Model& m, u32 id) {
    if (id == kNullId || id >= m.tails.size()) return Value::null();
    const auto& t = m.tails[id];
    Value out = Value::object();
    out.set("k", Value::string(tkind_name(t.kind)));
    switch (t.kind) {
        case TailKind::Typed:
            out.set("type", enc_type(m, t.a));
            out.set("init", enc_tail(m, t.b));
            break;
        case TailKind::Bind:
        case TailKind::In:
        case TailKind::Bare:
            out.set("v", enc_value(m, t.a));
            break;
        case TailKind::Out: {
            Array targets;
            for (u32 i = 0; i < t.b; ++i) targets.push_back(enc_ref(m, m.chld[t.a + i]));
            out.set("targets", Value::array(std::move(targets)));
            out.set("block", enc_container(m, t.c));
            break;
        }
        case TailKind::InOut:
            out.set("v", enc_ref(m, t.a));
            break;
        case TailKind::Body:
            out.set("v", enc_container(m, t.a));
            break;
    }
    return out;
}

Value enc_container(const Model& m, u32 id) {
    if (id == kNullId || id >= m.containers.size()) return Value::null();
    const auto& c = m.containers[id];
    Value out = Value::object();
    out.set("kind", Value::string(ckind_name(c.kind)));
    out.set("role", Value::string(crole_name(c.role)));
    Array entries;
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        entries.push_back(enc_entry(m, m.chld[c.entries_off + i]));
    }
    out.set("entries", Value::array(std::move(entries)));
    return out;
}

Value enc_entry(const Model& m, u32 id) {
    if (id == kNullId || id >= m.entries.size()) return Value::null();
    const auto& e = m.entries[id];
    Value out = Value::object();
    out.set("head", enc_ref(m, e.head));
    Array targs;
    for (u32 i = 0; i < e.typeargs_cnt; ++i) {
        targs.push_back(enc_type(m, m.chld[e.typeargs_off + i]));
    }
    out.set("typeargs", Value::array(std::move(targs)));
    out.set("params", enc_container(m, e.params));
    out.set("tail", enc_tail(m, e.tail));
    Array mounts;
    for (u32 i = 0; i < e.mounts_cnt; ++i) {
        mounts.push_back(enc_mount(m, m.chld[e.mounts_off + i]));
    }
    out.set("mounts", Value::array(std::move(mounts)));
    return out;
}

// ---------------------------------------------------------------------------
// Decoder
// ---------------------------------------------------------------------------

struct Ctx {
    Model* m = nullptr;
    std::string err;
    bool fail(const char* msg) {
        if (err.empty()) err = msg;
        return false;
    }
};

bool dec_ref(Ctx& c, const Value& v, u32& out);
bool dec_type(Ctx& c, const Value& v, u32& out);
bool dec_value(Ctx& c, const Value& v, u32& out);
bool dec_mount(Ctx& c, const Value& v, u32& out);
bool dec_tail(Ctx& c, const Value& v, u32& out);
bool dec_container(Ctx& c, const Value& v, u32& out);
bool dec_entry(Ctx& c, const Value& v, u32& out);

const Value* field(const Value& v, const char* key) { return v.get(key); }

bool str_field(const Value& v, const char* key, std::string& out) {
    const Value* f = field(v, key);
    if (!f || f->kind != Value::Kind::String) return false;
    out = f->s;
    return true;
}

bool dec_ref(Ctx& c, const Value& v, u32& out) {
    if (v.kind == Value::Kind::Null) { out = kNullId; return true; }
    if (v.kind != Value::Kind::Object) return c.fail("ref: expected object or null");
    std::string sc;
    if (!str_field(v, "scope", sc)) return c.fail("ref: missing scope");
    RefRec r;
    if (!parse_scope(sc, r.scope)) return c.fail("ref: bad scope");
    const Value* up = field(v, "up");
    r.up_levels = (up && up->kind == Value::Kind::Int) ? static_cast<u32>(up->i) : 0;

    std::vector<u32> pids;
    const Value* parts = field(v, "parts");
    if (parts && parts->kind == Value::Kind::Array) {
        for (const auto& pv : parts->a) {
            if (pv.kind != Value::Kind::Object) return c.fail("ref: bad part");
            PartRec p;
            std::string sep, nm;
            if (!str_field(pv, "sep", sep) || !parse_sep(sep, p.sep)) return c.fail("ref: bad part sep");
            if (!str_field(pv, "name", nm)) return c.fail("ref: bad part name");
            p.name = c.m->intern_string(nm);
            const Value* q = field(pv, "quoted");
            p.quoted = q && q->kind == Value::Kind::Bool && q->b;
            const Value* ord = field(pv, "ord");
            if (ord && ord->kind != Value::Kind::Null &&
                (ord->kind != Value::Kind::Int || ord->i < 0 || ord->i >= kNoOrdinal)) return c.fail("ref: bad list index");
            p.ordinal = (ord && ord->kind == Value::Kind::Int) ? static_cast<u32>(ord->i) : kNoOrdinal;
            pids.push_back(c.m->add_part(p));
        }
    }
    auto [off, cnt] = c.m->push_chld(pids);
    r.parts_off = off;
    r.parts_cnt = cnt;
    out = c.m->add_ref(r);
    return true;
}

bool dec_type(Ctx& c, const Value& v, u32& out) {
    if (v.kind == Value::Kind::Null) { out = kNullId; return true; }
    if (v.kind != Value::Kind::Object) return c.fail("type: expected object or null");
    std::string k;
    if (!str_field(v, "k", k)) return c.fail("type: missing k");
    TypeRec t;
    if (!parse_tykind(k, t.kind)) return c.fail("type: bad kind");
    switch (t.kind) {
        case TypeKind::Named: {
            const Value* a = field(v, "a");
            if (!a) return c.fail("type named: missing a");
            if (!dec_ref(c, *a, t.a)) return false;
            break;
        }
        case TypeKind::Seq: {
            const Value* a = field(v, "a");
            const Value* n = field(v, "n");
            if (!a || !n || n->kind != Value::Kind::Int) return c.fail("type seq: bad fields");
            if (!dec_type(c, *a, t.a)) return false;
            t.b = static_cast<u32>(n->i);
            break;
        }
        case TypeKind::Apply: {
            const Value* a = field(v, "a");
            const Value* args = field(v, "args");
            if (!a || !args || args->kind != Value::Kind::Array) return c.fail("type apply: bad fields");
            if (!dec_type(c, *a, t.a)) return false;
            std::vector<u32> ids;
            for (const auto& av : args->a) {
                u32 id = kNullId;
                if (!dec_type(c, av, id)) return false;
                ids.push_back(id);
            }
            auto [off, cnt] = c.m->push_chld(ids);
            t.b = off;
            t.c = cnt;
            break;
        }
        case TypeKind::Columns: {
            const Value* a = field(v, "a");
            const Value* names = field(v, "names");
            if (!a || !names || names->kind != Value::Kind::Array) return c.fail("type columns: bad fields");
            if (!dec_type(c, *a, t.a)) return false;
            std::vector<u32> ids;
            for (const auto& nv : names->a) {
                if (nv.kind != Value::Kind::String) return c.fail("type columns: bad name");
                ids.push_back(c.m->intern_string(nv.s));
            }
            auto [off, cnt] = c.m->push_chld(ids);
            t.b = off;
            t.c = cnt;
            break;
        }
        case TypeKind::Function: {
            const Value* params = field(v, "params");
            const Value* ret = field(v, "ret");
            if (!params || params->kind != Value::Kind::Array || !ret) return c.fail("type function: bad fields");
            std::vector<u32> ids;
            for (const auto& pv : params->a) {
                u32 id = kNullId;
                if (!dec_type(c, pv, id)) return false;
                ids.push_back(id);
            }
            auto [off, cnt] = c.m->push_chld(ids);
            t.a = off;
            t.b = cnt;
            if (!dec_type(c, *ret, t.c)) return false;
            break;
        }
    }
    out = c.m->add_type(t);
    return true;
}

bool dec_value(Ctx& c, const Value& v, u32& out) {
    if (v.kind == Value::Kind::Null) { out = kNullId; return true; }
    if (v.kind != Value::Kind::Object) return c.fail("value: expected object or null");
    std::string k;
    if (!str_field(v, "k", k)) return c.fail("value: missing k");
    ValueRec r;
    if (!parse_vkind(k, r.kind)) return c.fail("value: bad kind");
    switch (r.kind) {
        case ValueKind::Null:
        case ValueKind::NaN:
        case ValueKind::Inf:
        case ValueKind::NegInf:
            r.payload = 0;
            break;
        case ValueKind::Int: {
            const Value* f = field(v, "v");
            if (!f || f->kind != Value::Kind::Int) return c.fail("value int: missing v");
            r.payload = static_cast<u64>(f->i);
            break;
        }
        case ValueKind::Float: {
            const Value* f = field(v, "v");
            if (!f || (f->kind != Value::Kind::Float && f->kind != Value::Kind::Int &&
                       f->kind != Value::Kind::UInt)) {
                return c.fail("value float: missing v");
            }
            const double d = (f->kind == Value::Kind::Float)
                                 ? f->f
                                 : (f->kind == Value::Kind::UInt ? static_cast<double>(f->u)
                                                                 : static_cast<double>(f->i));
            r.payload = std::bit_cast<u64>(d);
            break;
        }
        case ValueKind::String: {
            const Value* f = field(v, "v");
            if (!f || f->kind != Value::Kind::String) return c.fail("value string: missing v");
            r.payload = c.m->intern_string(f->s);
            break;
        }
        case ValueKind::DataRef: {
            const Value* f = field(v, "v");
            if (!f || f->kind != Value::Kind::Object) return c.fail("value dataref: missing object v");
            DataRefRec dr;
            std::string s;
            if (!str_field(*f, "locator", s)) return c.fail("value dataref: missing locator");
            dr.locator = c.m->intern_string(s);
            if (const Value* pf = field(*f, "params")) {
                u32 cid = kNullId;
                if (!dec_container(c, *pf, cid)) return false;
                dr.params = cid;
            }
            if (str_field(*f, "algo", s)) dr.digest_algo = c.m->intern_string(s);
            if (str_field(*f, "digest", s)) dr.digest_hex = c.m->intern_string(s);
            r.payload = c.m->add_data_ref(dr);
            break;
        }
        case ValueKind::Ref:
        case ValueKind::Eval: {
            const Value* f = field(v, "v");
            if (!f) return c.fail("value ref: missing v");
            u32 id = kNullId;
            if (!dec_ref(c, *f, id)) return false;
            r.payload = id;
            break;
        }
        case ValueKind::Container: {
            const Value* f = field(v, "v");
            if (!f) return c.fail("value container: missing v");
            u32 id = kNullId;
            if (!dec_container(c, *f, id)) return false;
            r.payload = id;
            break;
        }
        case ValueKind::Mount: {
            const Value* f = field(v, "v");
            if (!f) return c.fail("value mount: missing v");
            u32 id = kNullId;
            if (!dec_mount(c, *f, id)) return false;
            r.payload = id;
            break;
        }
        case ValueKind::Entry: {
            const Value* f = field(v, "v");
            if (!f) return c.fail("value entry: missing v");
            u32 id = kNullId;
            if (!dec_entry(c, *f, id)) return false;
            r.payload = id;
            break;
        }
    }
    out = c.m->add_value(r);
    return true;
}

bool dec_mount(Ctx& c, const Value& v, u32& out) {
    if (v.kind == Value::Kind::Null) { out = kNullId; return true; }
    if (v.kind != Value::Kind::Object) return c.fail("mount: expected object or null");
    MountRec mr;
    const Value* is_ref = field(v, "is_ref");
    mr.is_ref = is_ref && is_ref->kind == Value::Kind::Bool && is_ref->b;
    std::string pk;
    if (!str_field(v, "pk", pk) || !parse_mpayload(pk, mr.payload_kind)) {
        return c.fail("mount: bad payload kind");
    }
    const Value* path = field(v, "path");
    if (!path) return c.fail("mount: missing path");
    if (!dec_ref(c, *path, mr.path)) return false;

    if (mr.payload_kind != MountPayloadKind::None) {
        const Value* payload = field(v, "payload");
        if (!payload) return c.fail("mount: missing payload");
        u32 id = kNullId;
        bool ok = false;
        switch (mr.payload_kind) {
            case MountPayloadKind::Value: ok = dec_value(c, *payload, id); break;
            case MountPayloadKind::Container: ok = dec_container(c, *payload, id); break;
            case MountPayloadKind::Mount: ok = dec_mount(c, *payload, id); break;
            case MountPayloadKind::None: ok = true; break;
        }
        if (!ok) return false;
        mr.payload = id;
    }
    out = c.m->add_mount(mr);
    return true;
}

bool dec_tail(Ctx& c, const Value& v, u32& out) {
    if (v.kind == Value::Kind::Null) { out = kNullId; return true; }
    if (v.kind != Value::Kind::Object) return c.fail("tail: expected object or null");
    std::string k;
    if (!str_field(v, "k", k)) return c.fail("tail: missing k");
    TailRec t;
    if (!parse_tkind(k, t.kind)) return c.fail("tail: bad kind");
    switch (t.kind) {
        case TailKind::Typed: {
            const Value* ty = field(v, "type");
            const Value* init = field(v, "init");
            if (!ty || !init) return c.fail("tail typed: bad fields");
            if (!dec_type(c, *ty, t.a)) return false;
            if (!dec_tail(c, *init, t.b)) return false;
            break;
        }
        case TailKind::Bind:
        case TailKind::In:
        case TailKind::Bare: {
            const Value* f = field(v, "v");
            if (!f) return c.fail("tail value: missing v");
            if (!dec_value(c, *f, t.a)) return false;
            break;
        }
        case TailKind::Out: {
            const Value* targets = field(v, "targets");
            const Value* block = field(v, "block");
            if (!targets || targets->kind != Value::Kind::Array || !block) {
                return c.fail("tail out: bad fields");
            }
            std::vector<u32> ids;
            for (const auto& tv : targets->a) {
                u32 id = kNullId;
                if (!dec_ref(c, tv, id)) return false;
                ids.push_back(id);
            }
            auto [off, cnt] = c.m->push_chld(ids);
            t.a = off;
            t.b = cnt;
            if (!dec_container(c, *block, t.c)) return false;
            break;
        }
        case TailKind::InOut: {
            const Value* f = field(v, "v");
            if (!f) return c.fail("tail inout: missing v");
            if (!dec_ref(c, *f, t.a)) return false;
            break;
        }
        case TailKind::Body: {
            const Value* f = field(v, "v");
            if (!f) return c.fail("tail body: missing v");
            if (!dec_container(c, *f, t.a)) return false;
            break;
        }
    }
    out = c.m->add_tail(t);
    return true;
}

bool dec_container(Ctx& c, const Value& v, u32& out) {
    if (v.kind == Value::Kind::Null) { out = kNullId; return true; }
    if (v.kind != Value::Kind::Object) return c.fail("container: expected object or null");
    std::string kind, role;
    ContainerRec rec;
    if (!str_field(v, "kind", kind) || !parse_ckind(kind, rec.kind)) {
        return c.fail("container: bad kind");
    }
    if (!str_field(v, "role", role) || !parse_crole(role, rec.role)) {
        return c.fail("container: bad role");
    }
    // Reserve first so children can be appended in pre-order.
    const u32 cid = c.m->reserve_container();
    std::vector<u32> eids;
    const Value* entries = field(v, "entries");
    if (entries && entries->kind == Value::Kind::Array) {
        for (const auto& ev : entries->a) {
            u32 id = kNullId;
            if (!dec_entry(c, ev, id)) return false;
            eids.push_back(id);
        }
    }
    auto [off, cnt] = c.m->push_chld(eids);
    c.m->containers[cid].kind = rec.kind;
    c.m->containers[cid].role = rec.role;
    c.m->containers[cid].entries_off = off;
    c.m->containers[cid].entries_cnt = cnt;
    out = cid;
    return true;
}

bool dec_entry(Ctx& c, const Value& v, u32& out) {
    if (v.kind == Value::Kind::Null) { out = kNullId; return true; }
    if (v.kind != Value::Kind::Object) return c.fail("entry: expected object or null");

    const u32 eid = c.m->reserve_entry();

    u32 head = kNullId;
    const Value* hv = field(v, "head");
    if (!hv) return c.fail("entry: missing head");
    if (!dec_ref(c, *hv, head)) return false;

    std::vector<u32> targs;
    const Value* tv = field(v, "typeargs");
    if (tv && tv->kind == Value::Kind::Array) {
        for (const auto& av : tv->a) {
            u32 id = kNullId;
            if (!dec_type(c, av, id)) return false;
            targs.push_back(id);
        }
    }
    auto [toff, tcnt] = c.m->push_chld(targs);

    u32 params = kNullId;
    const Value* pv = field(v, "params");
    if (pv && !dec_container(c, *pv, params)) return false;

    u32 tail = kNullId;
    const Value* tlv = field(v, "tail");
    if (tlv && !dec_tail(c, *tlv, tail)) return false;

    std::vector<u32> mids;
    const Value* mv = field(v, "mounts");
    if (mv && mv->kind == Value::Kind::Array) {
        for (const auto& av : mv->a) {
            u32 id = kNullId;
            if (!dec_mount(c, av, id)) return false;
            mids.push_back(id);
        }
    }
    auto [moff, mcnt] = c.m->push_chld(mids);

    c.m->entries[eid].head = head;
    c.m->entries[eid].typeargs_off = toff;
    c.m->entries[eid].typeargs_cnt = tcnt;
    c.m->entries[eid].params = params;
    c.m->entries[eid].tail = tail;
    c.m->entries[eid].mounts_off = moff;
    c.m->entries[eid].mounts_cnt = mcnt;
    out = eid;
    return true;
}

}  // namespace

Value to_json(const Model& m) {
    Value root = Value::object();
    root.set("format", Value::string("vsl-model/1"));
    root.set("package", enc_ref(m, m.package_ref));

    Array pmounts;
    for (u32 i = 0; i < m.package_mounts_cnt; ++i) {
        pmounts.push_back(enc_mount(m, m.chld[m.package_mounts_off + i]));
    }
    root.set("packageMounts", Value::array(std::move(pmounts)));

    Array usings;
    for (const auto& u : m.usings) {
        Value uv = Value::object();
        uv.set("ref", enc_ref(m, u.ref));
        Array um;
        for (u32 i = 0; i < u.mounts_cnt; ++i) {
            um.push_back(enc_mount(m, m.chld[u.mounts_off + i]));
        }
        uv.set("mounts", Value::array(std::move(um)));
        usings.push_back(std::move(uv));
    }
    root.set("usings", Value::array(std::move(usings)));

    Array entries;
    for (u32 eid : m.root_entries) entries.push_back(enc_entry(m, eid));
    root.set("entries", Value::array(std::move(entries)));
    if (!m.metadata_decls.empty()) {
        Array declarations;
        for (u32 id : m.metadata_decls) declarations.push_back(enc_entry(m, id));
        root.set("metadataDecls", Value::array(std::move(declarations)));
    }
    return root;
}

bool from_json(const Value& v, Model& out, std::string& err) {
    if (v.kind != Value::Kind::Object) {
        err = "root must be an object";
        return false;
    }
    if (const Value* fmt = field(v, "format")) {
        if (fmt->kind != Value::Kind::String || fmt->s != "vsl-model/1") {
            err = "unsupported vsl-model format version";
            return false;
        }
    }
    Model m;
    Ctx c;
    c.m = &m;

    const Value* pkg = field(v, "package");
    if (!pkg) {
        err = "missing package";
        return false;
    }
    if (!dec_ref(c, *pkg, m.package_ref)) { err = c.err; return false; }

    const Value* pm = field(v, "packageMounts");
    if (pm && pm->kind == Value::Kind::Array) {
        std::vector<u32> ids;
        for (const auto& x : pm->a) {
            u32 id = kNullId;
            if (!dec_mount(c, x, id)) { err = c.err; return false; }
            ids.push_back(id);
        }
        auto [off, cnt] = m.push_chld(ids);
        m.package_mounts_off = off;
        m.package_mounts_cnt = cnt;
    }

    const Value* us = field(v, "usings");
    if (us && us->kind == Value::Kind::Array) {
        for (const auto& uv : us->a) {
            if (uv.kind != Value::Kind::Object) { err = "using must be an object"; return false; }
            UsingRec nu;
            const Value* rv = field(uv, "ref");
            if (!rv) { err = "using: missing ref"; return false; }
            if (!dec_ref(c, *rv, nu.ref)) { err = c.err; return false; }
            std::vector<u32> ids;
            const Value* mv = field(uv, "mounts");
            if (mv && mv->kind == Value::Kind::Array) {
                for (const auto& x : mv->a) {
                    u32 id = kNullId;
                    if (!dec_mount(c, x, id)) { err = c.err; return false; }
                    ids.push_back(id);
                }
            }
            auto [off, cnt] = m.push_chld(ids);
            nu.mounts_off = off;
            nu.mounts_cnt = cnt;
            m.usings.push_back(nu);
        }
    }

    const Value* en = field(v, "entries");
    if (en && en->kind == Value::Kind::Array) {
        for (const auto& ev : en->a) {
            u32 id = kNullId;
            if (!dec_entry(c, ev, id)) { err = c.err; return false; }
            m.root_entries.push_back(id);
        }
    }

    if (const auto* declarations = field(v, "metadataDecls")) {
        if (declarations->kind != Value::Kind::Array) { err = "metadataDecls must be an array"; return false; }
        for (const auto& declaration : declarations->a) {
            u32 id = kNullId;
            if (!dec_entry(c, declaration, id)) { err = c.err; return false; }
            m.metadata_decls.push_back(id);
        }
    }
    if (!vsl::validate(m, &err)) return false;
    out = std::move(m);
    return true;
}

std::string model_to_json_string(const Model& m, int indent) { return dump(to_json(m), indent); }

bool model_from_json_string(std::string_view text, Model& out, std::string& err) {
    Value v;
    std::string perr;
    if (!parse(text, v, perr)) {
        err = "json parse: " + perr;
        return false;
    }
    return from_json(v, out, err);
}

}  // namespace vsl::json
