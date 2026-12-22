#include "vsl/vsl_c.h"
#include "model_handles.hpp"

#include "vsl/compose/composer.hpp"
#include "vsl/host/host.hpp"
#include "vsl/live/live_patch.hpp"
#include "vsl/model/arena.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/rules/pipeline.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <bit>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

struct VslPatch {
    vsl::Patch patch;
};

struct VslLiveSession {
    vsl::live::LivePatchSession session;
};

struct VslHost {
    vsl::host::ExtensionHost host;
};

struct VslCompileResult {
    vsl::host::CompileResult result;
};

namespace {

VslOwnedBuf copy_to_owned_buf(const void* data, size_t len) {
    if (!data || len == 0) return {nullptr, 0};
    auto* p = static_cast<uint8_t*>(std::malloc(len + 1));
    if (!p) return {nullptr, 0};
    std::memcpy(p, data, len);
    p[len] = 0;  // convenience NUL terminator for C string callers
    return {p, len};
}

VslOwnedBuf copy_str_to_owned_buf(std::string_view sv) {
    return copy_to_owned_buf(sv.data(), sv.size());
}

void set_err(VslOwnedBuf* err_out, std::string_view msg) {
    if (err_out) *err_out = copy_str_to_owned_buf(msg);
}

class CCallbackBackend final : public vsl::host::IBackendEmitter {
public:
    CCallbackBackend(std::string target, VslBackendFallbackFn fn, void* ud)
        : target_(std::move(target)), fn_(fn), ud_(ud) {}

    std::string target_name() const override { return target_; }

    vsl::host::BackendOutput emit(const vsl::rules::RuleContext& ctx,
                                  const vsl::profile::ProfileIndex& profile) const override {
        vsl::host::FallbackEmitFn fb;
        if (fn_) {
            fb = [this](const vsl::sema::GraphNode& node,
                        const vsl::rules::RuleContext& rctx,
                        vsl::host::BackendOutput& bo) -> bool {
                char buf[256] = {};
                int ok = fn_(ud_,
                             {node.canonical_path.data(), node.canonical_path.size()},
                             {node.type_name.data(), node.type_name.size()},
                             {node.name.data(), node.name.size()},
                             buf, sizeof(buf));
                if (!ok) return false;
                buf[sizeof(buf) - 1] = '\0';
                vsl::host::EmittedOp op;
                op.target_op = std::string(buf);
                op.node_path = node.canonical_path;
                op.source_type = node.type_name;
                op.via_vsl_binding = false;
                if (auto it = rctx.node_provenance.find(node.id);
                    it != rctx.node_provenance.end()) {
                    op.provenance = it->second;
                }
                bo.ops.push_back(std::move(op));
                return true;
            };
        }
        auto out = vsl::host::emit_with_bindings(ctx, profile, target_, fb);
        std::ostringstream oss;
        for (const auto& op : out.ops) {
            oss << op.target_op << " " << op.node_path;
            for (const auto& [k, v] : op.params) {
                oss << " " << k << "=" << v;
            }
            oss << (op.via_vsl_binding ? " [binding]" : " [native]") << "\n";
        }
        out.artifact_text = oss.str();
        return out;
    }

private:
    std::string target_;
    VslBackendFallbackFn fn_;
    void* ud_;
};

}  // namespace

extern "C" {

uint32_t vsl_c_abi_version(void) { return VSL_C_ABI_VERSION; }

void vsl_free_buf(VslOwnedBuf buf) { std::free(buf.data); }

VslModel* vsl_model_parse_text(const char* utf8, size_t len, VslOwnedBuf* err_out) {
    if (err_out) *err_out = {nullptr, 0};
    try {
        if (!utf8 && len > 0) {
            set_err(err_out, "null input pointer");
            return nullptr;
        }
        auto parsed = vsl::text::parse_text(std::string_view(utf8 ? utf8 : "", len));
        if (parsed.diags.has_errors()) {
            std::ostringstream oss;
            for (const auto& d : parsed.diags.items) {
                oss << d.code << " (" << d.line << ":" << d.col << "): " << d.message << "\n";
            }
            set_err(err_out, oss.str());
            return nullptr;
        }
        return new VslModel{std::move(parsed.model)};
    } catch (const std::exception& ex) {
        set_err(err_out, ex.what());
        return nullptr;
    } catch (...) {
        set_err(err_out, "unknown exception while parsing");
        return nullptr;
    }
}

void vsl_model_destroy(VslModel* model) { delete model; }

VslOwnedBuf vsl_model_print_text(const VslModel* model) {
    try {
        if (!model) return {nullptr, 0};
        std::string s = vsl::text::print_model(model->model);
        return copy_str_to_owned_buf(s);
    } catch (...) {
        return {nullptr, 0};
    }
}

uint64_t vsl_model_hash(const VslModel* model) {
    try {
        if (!model) return 0;
        return vsl::hash_model(model->model);
    } catch (...) {
        return 0;
    }
}

VslOwnedBuf vsl_model_encode_vslb(const VslModel* model, uint32_t flags) {
    try {
        if (!model) return {nullptr, 0};
        vsl::wire::EncodeOptions opts;
        opts.include_hashes = (flags & 1u) != 0;
        opts.include_spans = (flags & 2u) != 0;
        opts.include_source = (flags & 4u) != 0;
        opts.include_index = (flags & 8u) != 0;
        opts.index_kind = vsl::wire::IndexKind::Hash;
        auto bin = vsl::wire::encode(model->model, opts);
        return copy_to_owned_buf(bin.data(), bin.size());
    } catch (...) {
        return {nullptr, 0};
    }
}

VslModel* vsl_model_decode_vslb(const uint8_t* data, size_t len, VslOwnedBuf* err_out) {
    if (err_out) *err_out = {nullptr, 0};
    if (!data || len == 0) {
        set_err(err_out, "empty vslb buffer");
        return nullptr;
    }
    try {
        auto m = vsl::wire::decode(std::span<const vsl::u8>(data, len));
        return new VslModel{std::move(m)};
    } catch (const std::exception& ex) {
        set_err(err_out, ex.what());
        return nullptr;
    } catch (...) {
        set_err(err_out, "unknown error decoding vslb");
        return nullptr;
    }
}

VslPatch* vsl_model_diff(const VslModel* before, const VslModel* after) {
    try {
        if (!before || !after) return nullptr;
        return new VslPatch{vsl::diff_models(before->model, after->model)};
    } catch (...) {
        return nullptr;
    }
}

void vsl_patch_destroy(VslPatch* patch) { delete patch; }

size_t vsl_patch_op_count(const VslPatch* patch) {
    return patch ? patch->patch.ops.size() : 0;
}

VslModel* vsl_model_apply_patch(const VslModel* base, const VslPatch* patch) {
    if (!base || !patch) return nullptr;
    try {
        return new VslModel{vsl::apply_patch(base->model, patch->patch)};
    } catch (...) {
        return nullptr;
    }
}

VslOwnedBuf vsl_patch_encode_vsld(const VslPatch* patch) {
    try {
        if (!patch) return {nullptr, 0};
        auto bin = vsl::wire::encode_patch(patch->patch);
        return copy_to_owned_buf(bin.data(), bin.size());
    } catch (...) {
        return {nullptr, 0};
    }
}

VslPatch* vsl_patch_decode_vsld(const uint8_t* data, size_t len, VslOwnedBuf* err_out) {
    if (err_out) *err_out = {nullptr, 0};
    if (!data || len == 0) {
        set_err(err_out, "empty vsld buffer");
        return nullptr;
    }
    try {
        auto p = vsl::wire::decode_patch(std::span<const vsl::u8>(data, len));
        return new VslPatch{std::move(p)};
    } catch (const std::exception& ex) {
        set_err(err_out, ex.what());
        return nullptr;
    } catch (...) {
        set_err(err_out, "unknown error decoding vsld");
        return nullptr;
    }
}

namespace {

vsl::u32 entry_value_id(const vsl::Model& m, vsl::u32 eid) {
    if (eid == vsl::kNullId || eid >= m.entries.size()) return vsl::kNullId;
    vsl::u32 tid = m.entries[eid].tail;
    if (tid == vsl::kNullId || tid >= m.tails.size()) return vsl::kNullId;
    const auto& t = m.tails[tid];
    if (t.kind == vsl::TailKind::Bind || t.kind == vsl::TailKind::In || t.kind == vsl::TailKind::Bare) {
        return t.a;
    }
    if (t.kind == vsl::TailKind::Typed && t.b != vsl::kNullId && t.b < m.tails.size()) {
        const auto& init = m.tails[t.b];
        if (init.kind == vsl::TailKind::Bind || init.kind == vsl::TailKind::In ||
            init.kind == vsl::TailKind::Bare) {
            return init.a;
        }
    }
    return vsl::kNullId;
}

vsl::u32 entry_child_container_id(const vsl::Model& m, vsl::u32 eid) {
    if (eid == vsl::kNullId || eid >= m.entries.size()) return vsl::kNullId;
    vsl::u32 tid = m.entries[eid].tail;
    if (tid == vsl::kNullId || tid >= m.tails.size()) return vsl::kNullId;
    const auto& t = m.tails[tid];
    if (t.kind == vsl::TailKind::Body) return t.a;
    if (t.kind == vsl::TailKind::Out) return t.c;
    vsl::u32 vid = entry_value_id(m, eid);
    if (vid != vsl::kNullId && vid < m.values.size() &&
        m.values[vid].kind == vsl::ValueKind::Container) {
        return static_cast<vsl::u32>(m.values[vid].payload);
    }
    return vsl::kNullId;
}

}  // namespace

VslOwnedBuf vsl_model_package(const VslModel* model) {
    try {
        if (!model || model->model.package_ref == vsl::kNullId) return {nullptr, 0};
        return copy_str_to_owned_buf(model->model.format_ref(model->model.package_ref));
    } catch (...) {
        return {nullptr, 0};
    }
}

size_t vsl_model_root_count(const VslModel* model) {
    return model ? model->model.root_entries.size() : 0;
}

uint32_t vsl_model_root_at(const VslModel* model, size_t index) {
    if (!model || index >= model->model.root_entries.size()) return 0;
    return model->model.root_entries[index];
}

VslOwnedBuf vsl_model_entry_name(const VslModel* model, uint32_t entry_id) {
    try {
        if (!model || entry_id == 0 || entry_id >= model->model.entries.size()) return {nullptr, 0};
        const auto& e = model->model.entries[entry_id];
        if (e.head == vsl::kNullId) return {nullptr, 0};
        return copy_str_to_owned_buf(model->model.format_ref(e.head));
    } catch (...) {
        return {nullptr, 0};
    }
}

VslOwnedBuf vsl_model_entry_type(const VslModel* model, uint32_t entry_id) {
    try {
        if (!model || entry_id == 0 || entry_id >= model->model.entries.size()) return {nullptr, 0};
        const auto& m = model->model;
        vsl::u32 tid = m.entries[entry_id].tail;
        if (tid == vsl::kNullId || tid >= m.tails.size()) return {nullptr, 0};
        const auto& t = m.tails[tid];
        if (t.kind != vsl::TailKind::Typed || t.a == vsl::kNullId || t.a >= m.types.size()) {
            return {nullptr, 0};
        }
        const auto& ty = m.types[t.a];
        if (ty.kind == vsl::TypeKind::Named && ty.a != vsl::kNullId) {
            return copy_str_to_owned_buf(m.format_ref(ty.a));
        }
        return {nullptr, 0};
    } catch (...) {
        return {nullptr, 0};
    }
}

uint64_t vsl_model_entry_hash(const VslModel* model, uint32_t entry_id) {
    try {
        if (!model || entry_id == 0 || entry_id >= model->model.entries.size()) return 0;
        return vsl::hash_entry(model->model, entry_id);
    } catch (...) {
        return 0;
    }
}

VslValueKind vsl_model_entry_value_kind(const VslModel* model, uint32_t entry_id) {
    if (!model) return VSL_VAL_NONE;
    vsl::u32 vid = entry_value_id(model->model, entry_id);
    if (vid == vsl::kNullId || vid >= model->model.values.size()) return VSL_VAL_NONE;
    switch (model->model.values[vid].kind) {
        case vsl::ValueKind::Null: return VSL_VAL_NULL;
        case vsl::ValueKind::Int: return VSL_VAL_INT;
        case vsl::ValueKind::Float: return VSL_VAL_FLOAT;
        case vsl::ValueKind::String: return VSL_VAL_STRING;
        case vsl::ValueKind::Ref: return VSL_VAL_REF;
        case vsl::ValueKind::Container: return VSL_VAL_CONTAINER;
        case vsl::ValueKind::Eval: return VSL_VAL_EVAL;
        default: return VSL_VAL_OTHER;
    }
}

int64_t vsl_model_entry_int_val(const VslModel* model, uint32_t entry_id) {
    if (!model) return 0;
    vsl::u32 vid = entry_value_id(model->model, entry_id);
    if (vid == vsl::kNullId || vid >= model->model.values.size()) return 0;
    const auto& v = model->model.values[vid];
    if (v.kind == vsl::ValueKind::Int) return static_cast<int64_t>(v.payload);
    return 0;
}

double vsl_model_entry_float_val(const VslModel* model, uint32_t entry_id) {
    if (!model) return 0.0;
    vsl::u32 vid = entry_value_id(model->model, entry_id);
    if (vid == vsl::kNullId || vid >= model->model.values.size()) return 0.0;
    const auto& v = model->model.values[vid];
    if (v.kind == vsl::ValueKind::Float) return std::bit_cast<double>(v.payload);
    if (v.kind == vsl::ValueKind::Int) return static_cast<double>(static_cast<int64_t>(v.payload));
    return 0.0;
}

VslOwnedBuf vsl_model_entry_str_val(const VslModel* model, uint32_t entry_id) {
    try {
        if (!model) return {nullptr, 0};
        vsl::u32 vid = entry_value_id(model->model, entry_id);
        if (vid == vsl::kNullId || vid >= model->model.values.size()) return {nullptr, 0};
        const auto& m = model->model;
        const auto& v = m.values[vid];
        if (v.kind == vsl::ValueKind::String) {
            return copy_str_to_owned_buf(m.str(static_cast<vsl::u32>(v.payload)));
        }
        if (v.kind == vsl::ValueKind::Ref || v.kind == vsl::ValueKind::Eval) {
            return copy_str_to_owned_buf(m.format_ref(static_cast<vsl::u32>(v.payload)));
        }
        return {nullptr, 0};
    } catch (...) {
        return {nullptr, 0};
    }
}

size_t vsl_model_entry_child_count(const VslModel* model, uint32_t entry_id) {
    if (!model) return 0;
    vsl::u32 cid = entry_child_container_id(model->model, entry_id);
    if (cid == vsl::kNullId || cid >= model->model.containers.size()) return 0;
    return model->model.containers[cid].entries_cnt;
}

uint32_t vsl_model_entry_child_at(const VslModel* model, uint32_t entry_id, size_t index) {
    if (!model) return 0;
    vsl::u32 cid = entry_child_container_id(model->model, entry_id);
    if (cid == vsl::kNullId || cid >= model->model.containers.size()) return 0;
    const auto& c = model->model.containers[cid];
    if (index >= c.entries_cnt) return 0;
    const size_t pos = static_cast<size_t>(c.entries_off) + index;
    if (pos >= model->model.chld.size()) return 0;
    return model->model.chld[pos];
}

size_t vsl_model_metadata_decl_count(const VslModel* model) {
    return model ? model->model.metadata_decls.size() : 0;
}

uint32_t vsl_model_metadata_decl_id(const VslModel* model, size_t index) {
    return index < vsl_model_metadata_decl_count(model) ? model->model.metadata_decls[index] : 0;
}

int vsl_model_entry_mount_is_ref(const VslModel* model, uint32_t entry_id, size_t index) {
    if (index >= vsl_model_entry_mount_count(model, entry_id)) return 0;
    const auto& m = model->model;
    const auto pos = m.entries[entry_id].mounts_off + index;
    return pos < m.chld.size() && m.chld[pos] < m.mounts.size() && m.mounts[m.chld[pos]].is_ref;
}

size_t vsl_model_entry_mount_count(const VslModel* model, uint32_t entry_id) {
    if (!model || entry_id == 0 || entry_id >= model->model.entries.size()) return 0;
    return model->model.entries[entry_id].mounts_cnt;
}

VslOwnedBuf vsl_model_entry_mount_name(const VslModel* model, uint32_t entry_id, size_t index) {
    try {
        if (!model || entry_id == 0 || entry_id >= model->model.entries.size()) return {nullptr, 0};
        const auto& m = model->model;
        const auto& e = m.entries[entry_id];
        if (index >= e.mounts_cnt) return {nullptr, 0};
        const size_t pos = static_cast<size_t>(e.mounts_off) + index;
        if (pos >= m.chld.size()) return {nullptr, 0};
        vsl::u32 mid = m.chld[pos];
        if (mid == vsl::kNullId || mid >= m.mounts.size()) return {nullptr, 0};
        const auto& mr = m.mounts[mid];
        if (mr.path == vsl::kNullId) return {nullptr, 0};
        return copy_str_to_owned_buf(m.format_ref(mr.path));
    } catch (...) {
        return {nullptr, 0};
    }
}

/* ---------------------------------------------------------------------------
 * L1 Zero-Copy Read-Only VSLB View
 * --------------------------------------------------------------------------- */

VslView* vsl_view_open(const uint8_t* data, size_t len, uint32_t flags, VslOwnedBuf* err_out) {
    if (err_out) *err_out = {nullptr, 0};
    if (!data || len == 0) {
        set_err(err_out, "empty vslb buffer");
        return nullptr;
    }
    try {
        auto span = std::span<const vsl::u8>(data, len);
        vsl::wire::VslbView v = vsl::wire::VslbView::open(span);
        if ((flags & VSL_VIEW_FLAG_VERIFY) != 0u) {
            std::string err;
            if (!v.verify(&err)) {
                set_err(err_out, err);
                return nullptr;
            }
        }
        return new VslView{std::move(v), span};
    } catch (const std::exception& ex) {
        set_err(err_out, ex.what());
        return nullptr;
    } catch (...) {
        set_err(err_out, "unknown error opening vslb view");
        return nullptr;
    }
}

void vsl_view_close(VslView* view) { delete view; }

int vsl_view_is_verified(const VslView* view) {
    return (view && view->view.verified()) ? 1 : 0;
}

int vsl_view_is_aligned(const VslView* view) {
    return (view && view->view.is_aligned()) ? 1 : 0;
}

uint64_t vsl_view_model_hash(const VslView* view) {
    return view ? view->view.model_hash() : 0;
}

uint32_t vsl_view_entry_count(const VslView* view) {
    return view ? view->view.entry_count() : 0;
}

uint32_t vsl_view_root_count(const VslView* view) {
    return view ? view->view.root_entry_count() : 0;
}

uint32_t vsl_view_root_id(const VslView* view, uint32_t index) {
    return view ? view->view.root_entry_id(index) : 0;
}

uint32_t vsl_view_metadata_decl_count(const VslView* view) {
    return view ? view->view.metadata_decl_count() : 0;
}

uint32_t vsl_view_metadata_decl_id(const VslView* view, uint32_t index) {
    return view ? view->view.metadata_decl_id(index) : 0;
}

uint32_t vsl_view_find_entry(const VslView* view, const char* address, size_t address_len) {
    if (!view || (!address && address_len > 0)) return 0;
    return view->view.find_entry(std::string_view(address ? address : "", address_len));
}

int vsl_view_get_entry_info(const VslView* view, uint32_t entry_id, VslViewEntryInfo* out_info) {
    if (!view || !out_info || entry_id == vsl::kNullId || entry_id > view->view.entry_count()) {
        return 0;
    }
    std::memset(out_info, 0, sizeof(*out_info));
    const auto& v = view->view;
    const std::string_view name = v.entry_name(entry_id);
    const std::string_view tname = v.entry_type_name(entry_id);
    out_info->name = {name.data(), name.size()};
    out_info->type_name = {tname.data(), tname.size()};
    out_info->hash = v.entry_hash_at(entry_id);
    const vsl::u32 tid = v.entry_tail(entry_id);
    const vsl::u32 body = v.tail_body_container(tid);
    out_info->body_container = body;
    out_info->child_count = body != vsl::kNullId ? v.container_entry_count(body) : 0;
    out_info->mount_count = v.entry_mount_count(entry_id);

    const vsl::u32 vid = v.entry_value_id(entry_id);
    if (vid == vsl::kNullId || vid > v.value_count()) {
        out_info->value_kind = body != vsl::kNullId ? VSL_VAL_CONTAINER : VSL_VAL_NONE;
        return 1;
    }
    const auto vk = static_cast<vsl::ValueKind>(v.value_kind(vid));
    const vsl::u64 payload = v.value_payload(vid);
    switch (vk) {
        case vsl::ValueKind::Null:
            out_info->value_kind = VSL_VAL_NULL;
            break;
        case vsl::ValueKind::Int:
            out_info->value_kind = VSL_VAL_INT;
            out_info->int_val = std::bit_cast<int64_t>(payload);
            break;
        case vsl::ValueKind::Float:
            out_info->value_kind = VSL_VAL_FLOAT;
            out_info->float_val = std::bit_cast<double>(payload);
            break;
        case vsl::ValueKind::String: {
            out_info->value_kind = VSL_VAL_STRING;
            const std::string_view sv = v.string_at(static_cast<vsl::u32>(payload));
            out_info->str_val = {sv.data(), sv.size()};
            break;
        }
        case vsl::ValueKind::Ref:
            out_info->value_kind = VSL_VAL_REF;
            break;
        case vsl::ValueKind::Container:
            out_info->value_kind = VSL_VAL_CONTAINER;
            break;
        case vsl::ValueKind::Eval:
            out_info->value_kind = VSL_VAL_EVAL;
            break;
        default:
            out_info->value_kind = VSL_VAL_OTHER;
            break;
    }
    return 1;
}

uint32_t vsl_view_container_entry_count(const VslView* view, uint32_t container_id) {
    return view ? view->view.container_entry_count(container_id) : 0;
}

uint32_t vsl_view_container_entry_at(const VslView* view, uint32_t container_id, uint32_t index) {
    return view ? view->view.container_entry_at(container_id, index) : 0;
}

int vsl_view_walk_preorder(const VslView* view, VslViewWalkFn cb, void* user_data) {
    if (!view || !cb || !view->view.verified()) return 0;
    try {
        return view->view.for_each_entry_preorder_verified(
                   [cb, user_data](vsl::u32 eid, vsl::u32 depth) -> bool {
                       return cb(user_data, eid, depth) != 0;
                   })
                   ? 1
                   : 0;
    } catch (...) {
        return 0;
    }
}

/* ---------------------------------------------------------------------------
 * L4 / L5: Multi-Layer Composition & Real-Time Hot-Patch Session
 * --------------------------------------------------------------------------- */

VslModel* vsl_compose_models(const VslModel* const* layers,
                             size_t layer_count,
                             int prune_inactive,
                             VslOwnedBuf* err_out) {
    if (err_out) *err_out = {nullptr, 0};
    try {
        if (!layers && layer_count > 0) {
            set_err(err_out, "null layers pointer");
            return nullptr;
        }
        std::vector<vsl::Model> vec;
        vec.reserve(layer_count);
        for (size_t i = 0; i < layer_count; ++i) {
            if (!layers[i]) {
                set_err(err_out, "null layer element");
                return nullptr;
            }
            vec.push_back(layers[i]->model);
        }
        auto res = vsl::compose::compose_models(vec, {}, prune_inactive != 0);
        if (!res.ok) {
            std::ostringstream oss;
            for (size_t i = 0; i < res.errors.size(); ++i) {
                if (i > 0) oss << "; ";
                oss << res.errors[i];
            }
            set_err(err_out, res.errors.empty() ? "compose failed" : oss.str());
            return nullptr;
        }
        return new VslModel{std::move(res.model)};
    } catch (const std::exception& ex) {
        set_err(err_out, ex.what());
        return nullptr;
    } catch (...) {
        set_err(err_out, "unknown error composing models");
        return nullptr;
    }
}

VslModel* vsl_compute_sparse_over(const VslModel* base, const VslModel* edited) {
    if (!base || !edited) return nullptr;
    try {
        return new VslModel{vsl::compose::compute_sparse_over(base->model, edited->model)};
    } catch (...) {
        return nullptr;
    }
}

VslLiveSession* vsl_live_session_create(const VslModel* initial) {
    try {
        if (initial) return new VslLiveSession{vsl::live::LivePatchSession(initial->model)};
        return new VslLiveSession{vsl::live::LivePatchSession()};
    } catch (...) {
        return nullptr;
    }
}

void vsl_live_session_destroy(VslLiveSession* sess) { delete sess; }

uint64_t vsl_live_session_hash(const VslLiveSession* sess) {
    return sess ? sess->session.current_hash() : 0;
}

uint64_t vsl_live_session_seq(const VslLiveSession* sess) {
    return sess ? sess->session.sequence() : 0;
}

int vsl_live_session_diff_and_commit(VslLiveSession* sess,
                                     const VslModel* next,
                                     VslLiveFrameInfo* out_info,
                                     VslOwnedBuf* out_wire) {
    if (out_info) std::memset(out_info, 0, sizeof(*out_info));
    if (out_wire) *out_wire = {nullptr, 0};
    if (!sess || !next) return 0;
    try {
        auto frame = sess->session.diff_and_commit(next->model);
        if (out_wire && !frame.wire_bytes.empty()) {
            *out_wire = copy_to_owned_buf(frame.wire_bytes.data(), frame.wire_bytes.size());
            if (!out_wire->data) {
                std::string rerr;
                (void)sess->session.rollback(rerr);
                return 0;
            }
        }
        if (out_info) {
            out_info->seq = frame.seq;
            out_info->base_hash = frame.base_hash;
            out_info->target_hash = frame.target_hash;
            out_info->is_value_only = frame.is_value_only ? 1 : 0;
            out_info->dirty_path_count = frame.dirty_paths.size();
        }
        return 1;
    } catch (...) {
        return 0;
    }
}

int vsl_live_session_apply_wire(VslLiveSession* sess,
                                uint64_t seq,
                                uint64_t base_hash,
                                uint64_t target_hash,
                                int is_value_only,
                                const uint8_t* wire,
                                size_t wire_len,
                                VslOwnedBuf* err_out) {
    if (err_out) *err_out = {nullptr, 0};
    if (!sess || (!wire && wire_len > 0)) {
        set_err(err_out, "invalid arguments");
        return 0;
    }
    try {
        vsl::live::LivePatchFrame frame;
        frame.seq = seq;
        frame.base_hash = base_hash;
        frame.target_hash = target_hash;
        frame.is_value_only = is_value_only != 0;
        if (wire && wire_len > 0) {
            frame.wire_bytes.assign(wire, wire + wire_len);
        }
        std::string err;
        if (!sess->session.apply_frame(frame, err)) {
            set_err(err_out, err);
            return 0;
        }
        return 1;
    } catch (const std::exception& ex) {
        set_err(err_out, ex.what());
        return 0;
    } catch (...) {
        set_err(err_out, "unknown error applying live wire frame");
        return 0;
    }
}

int vsl_live_session_rollback(VslLiveSession* sess, VslOwnedBuf* err_out) {
    if (err_out) *err_out = {nullptr, 0};
    if (!sess) {
        set_err(err_out, "null session");
        return 0;
    }
    try {
        std::string err;
        if (!sess->session.rollback(err)) {
            set_err(err_out, err);
            return 0;
        }
        return 1;
    } catch (const std::exception& ex) {
        set_err(err_out, ex.what());
        return 0;
    } catch (...) {
        set_err(err_out, "unknown error rolling back live session");
        return 0;
    }
}

VslHost* vsl_host_create(void) {
    try {
        return new VslHost{};
    } catch (...) {
        return nullptr;
    }
}

void vsl_host_destroy(VslHost* host) { delete host; }

int vsl_host_load_profile_text(VslHost* host,
                               const char* utf8,
                               size_t len,
                               VslOwnedBuf* err_out) {
    if (err_out) *err_out = {nullptr, 0};
    try {
        if (!host || (!utf8 && len > 0)) {
            set_err(err_out, "invalid arguments");
            return 0;
        }
        std::vector<vsl::profile::ProfileDiag> diags;
        bool ok = host->host.load_profile_text(std::string_view(utf8 ? utf8 : "", len), diags);
        if (!ok) {
            std::ostringstream oss;
            for (const auto& d : diags) oss << d.code << ": " << d.message << "\n";
            set_err(err_out, oss.str());
            return 0;
        }
        return 1;
    } catch (const std::exception& ex) {
        set_err(err_out, ex.what());
        return 0;
    } catch (...) {
        set_err(err_out, "unknown exception while loading profile");
        return 0;
    }
}

int vsl_host_register_c_backend(VslHost* host,
                                const char* target_name,
                                VslBackendFallbackFn fallback_fn,
                                void* user_data) {
    try {
        if (!host || !target_name || target_name[0] == '\0') return 0;
        host->host.register_backend(
            std::make_shared<CCallbackBackend>(target_name, fallback_fn, user_data));
        return 1;
    } catch (...) {
        return 0;
    }
}

int vsl_host_unregister_backend(VslHost* host, const char* target_name) {
    try {
        if (!host || !target_name) return 0;
        return host->host.unregister_backend(target_name) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

VslCompileResult* vsl_host_compile(const VslHost* host,
                                   const VslModel* model,
                                   const char* target_backend) {
    try {
        if (!host || !model) return nullptr;
        std::string_view target = target_backend ? std::string_view(target_backend) : std::string_view{};
        return new VslCompileResult{host->host.compile(model->model, target)};
    } catch (...) {
        return nullptr;
    }
}

void vsl_compile_result_destroy(VslCompileResult* res) { delete res; }

int vsl_compile_result_ok(const VslCompileResult* res) {
    return (res && !res->result.has_errors()) ? 1 : 0;
}

size_t vsl_compile_result_diag_count(const VslCompileResult* res) {
    if (!res) return 0;
    size_t n = res->result.sema.diags.size();
    if (res->result.rules_ctx) n += res->result.rules_ctx->diags.size();
    if (res->result.backend) n += res->result.backend->diags.size();
    return n;
}

VslOwnedBuf vsl_compile_result_format_diags(const VslCompileResult* res) {
    try {
    if (!res) return {nullptr, 0};
    std::ostringstream oss;
    for (const auto& d : res->result.sema.diags) {
        oss << d.code << " [" << d.path << "]: " << d.message << "\n";
    }
    if (res->result.rules_ctx) {
        for (const auto& d : res->result.rules_ctx->diags) {
            oss << d.code << " [" << d.origin_path << "]: " << d.message << "\n";
        }
    }
    if (res->result.backend) {
        for (const auto& d : res->result.backend->diags) {
            oss << d.code << " [" << d.path << "]: " << d.message << "\n";
        }
    }
    return copy_str_to_owned_buf(oss.str());
    } catch (...) {
        return {nullptr, 0};
    }
}

size_t vsl_compile_result_op_count(const VslCompileResult* res) {
    if (!res || !res->result.backend) return 0;
    return res->result.backend->ops.size();
}

VslOwnedBuf vsl_compile_result_backend_artifact(const VslCompileResult* res) {
    try {
        if (!res || !res->result.backend) return {nullptr, 0};
        return copy_str_to_owned_buf(res->result.backend->artifact_text);
    } catch (...) {
        return {nullptr, 0};
    }
}

VslModel* vsl_compile_result_export_lowered(const VslCompileResult* res) {
    try {
        if (!res || !res->result.rules_ctx) return nullptr;
        return new VslModel{vsl::rules::export_lowered_model(*res->result.rules_ctx)};
    } catch (...) {
        return nullptr;
    }
}

}  // extern "C"
