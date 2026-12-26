#include "bridge.hpp"
#include "replica_view.hpp"
#include "model_handles.hpp"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::live_c;
const VslReplicaView* vsl_live_replica_view(const VslLiveReplica* h) {
    return h ? borrow(h->value) : nullptr;
}
VslLiveStatus vsl_replica_view_ack(const VslReplicaView* v, VslLiveAck* out) {
    return guard([&] { require(v && out); *out = ack(applied(v).ack()); });
}

namespace {
thread_local char last_error[512]{};
constexpr VslLiveOptions defaults{sizeof(VslLiveOptions),VSL_LIVE_ABI_VERSION,VSL_LIVE_NAMED,
                                  4 * 1024 * 1024,live::max_frame_bytes,live::max_frame_items};
size_t checked_size(uint64_t n) {
    if (n > SIZE_MAX) throw std::length_error("size exceeds address space");
    return static_cast<size_t>(n);
}
const VslLiveOptions& options(const VslLiveOptions* o) {
    if (!o) return defaults;
    if (o->struct_size < sizeof(defaults) || o->version != VSL_LIVE_ABI_VERSION)
        throw Failure{VSL_LIVE_UNSUPPORTED_VERSION,"unsupported options size or version"};
    require(o->encoding <= VSL_LIVE_ADAPTIVE,"unknown encoding");
    return *o;
}
live::CheckpointLimits limits(const VslLiveOptions& o) {
    return {checked_size(o.checkpoint_bytes),checked_size(o.checkpoint_items)};
}
template<class T, class F> VslLiveStatus create(T** out, F f) noexcept {
    return guard([&] {
        require(out);
        *out = nullptr;
        *out = new T{f()};
    });
}
template<class F> VslLiveStatus packet(VslLivePacket** out, F f) noexcept {
    return guard([&] {
        require(out);
        *out = nullptr;
        auto p = std::make_shared<live::Packet>();
        auto handle = std::make_unique<VslLivePacket>(VslLivePacket{p});
        *p = f();
        *out = handle.release();
    });
}
compose::SharedSchema freeze(std::span<const u8> data) {
    require(!data.empty(),"empty VSLB");
    return std::make_shared<compose::Schema>(wire::FrozenModel(std::vector<u8>(data.begin(),data.end())).view());
}
template<class Map> const auto& nth(const Map& items, uint64_t i) {
    if (i >= items.size()) throw std::out_of_range("index outside schema");
    return std::next(items.begin(),static_cast<std::ptrdiff_t>(i))->second;
}
VslLiveField describe(const compose::FieldDescriptor& f) {
    uint32_t kind = f.kind == ValueKind::Int ? VSL_LIVE_INT : f.kind == ValueKind::Float ? VSL_LIVE_FLOAT : VSL_LIVE_STRING;
    return {f.id,f.index,kind,{f.name.data(),f.name.size()}};
}
std::optional<u64> expected_hash(const uint64_t* p) { return p ? std::optional<u64>(*p) : std::nullopt; }
}

VslLiveStatus vsl::live_c::diagnostic(VslLiveStatus code, const char* message) noexcept {
    const char* text = message ? message : "";
    size_t n = (std::min)(sizeof(last_error)-1,std::strlen(text));
    std::memmove(last_error,text,n);
    last_error[n] = 0;
    return code;
}
extern "C" {
uint32_t vsl_live_abi_version(void) { return VSL_LIVE_ABI_VERSION; }
const char* vsl_live_last_error(void) { return last_error; }
VslLiveStatus vsl_live_options_init(VslLiveOptions* out, uint32_t size) {
    return guard([&] {
        require(out);
        if (size < sizeof(defaults)) throw Failure{VSL_LIVE_UNSUPPORTED_VERSION,"options too small"};
        *out = defaults;
    });
}
VslLiveStatus vsl_live_schema_from_model(const VslModel* m, VslLiveSchema** out) {
    return create(out,[&] {
        require(m);
        return std::make_shared<compose::Schema>(wire::FrozenModel(m->model).view());
    });
}
VslLiveStatus vsl_live_schema_from_vslb(VslLiveBytes b, VslLiveSchema** out) {
    return create(out,[&] { return freeze(bytes(b)); });
}
VslLiveStatus vsl_live_schema_from_view(const VslView* v, VslLiveSchema** out) {
    return create(out,[&] { require(v); return freeze(v->bytes); });
}
VslLiveStatus vsl_live_schema_retain(const VslLiveSchema* s, VslLiveSchema** out) {
    return create(out,[&] { require(s); return s->value; });
}
void vsl_live_schema_destroy(VslLiveSchema* s) { delete s; }
VslLiveStatus vsl_live_schema_hash(const VslLiveSchema* s, uint64_t* hash, uint64_t* base) {
    return guard([&] { require(s && hash && base); *hash=s->value->hash(); *base=s->value->base_hash(); });
}
VslLiveStatus vsl_live_schema_type_count(const VslLiveSchema* s, uint64_t* count) {
    return guard([&] { require(s && count); *count=s->value->types().size(); });
}
VslLiveStatus vsl_live_schema_type_at(const VslLiveSchema* s, uint64_t i, VslLiveString* name, uint64_t* count) {
    return guard([&] {
        require(s && name && count);
        auto& type = nth(s->value->types(),i);
        *name = {type.name.data(),type.name.size()};
        *count = type.fields.size();
    });
}
VslLiveStatus vsl_live_schema_field_at(const VslLiveSchema* s, VslLiveString type, uint64_t i, VslLiveField* out) {
    return guard([&] { require(s && out); *out=describe(nth(s->value->type(view(type)).fields,i)); });
}
VslLiveStatus vsl_live_schema_field(const VslLiveSchema* s, VslLiveString type, VslLiveString field, VslLiveField* out) {
    return guard([&] { require(s && out); *out=describe(s->value->type(view(type)).field(view(field))); });
}

VslLiveStatus vsl_live_changes_create(VslLiveChanges** out) {
    return create(out,[] { return compose::ChangeSet{}; });
}
void vsl_live_changes_destroy(VslLiveChanges* c) { delete c; }
VslLiveStatus vsl_live_changes_clear(VslLiveChanges* c) { return guard([&] { require(c); c->value.clear(); }); }
VslLiveStatus vsl_live_changes_set(VslLiveChanges* c, uint64_t id, VslLiveString field, VslLiveScalar v) {
    return guard([&] { require(c); c->value.emplace_back(compose::SetField{id,str(field),scalar(v)}); });
}
VslLiveStatus vsl_live_changes_reset(VslLiveChanges* c, uint64_t id, VslLiveString field) {
    return guard([&] { require(c); c->value.emplace_back(compose::ResetField{id,str(field)}); });
}
VslLiveStatus vsl_live_changes_splice(VslLiveChanges* c, VslLiveString list, uint32_t start, uint32_t remove,
                                     const VslLiveInstance* rows, size_t count) {
    return guard([&] {
        require(c && (rows || !count));
        if (count > live::max_frame_items) throw std::length_error("too many instances");
        compose::Splice op{str(list),start,remove,{}};
        op.insert.reserve(count);
        for (size_t i=0;i<count;++i) op.insert.push_back({rows[i].id,str(rows[i].prototype)});
        c->value.emplace_back(std::move(op));
    });
}
VslLiveStatus vsl_live_changes_move(VslLiveChanges* c, uint64_t id, VslLiveString list, uint32_t index) {
    return guard([&] { require(c); c->value.emplace_back(compose::Move{id,str(list),index}); });
}
VslLiveStatus vsl_live_changes_append(VslLiveChanges* c, uint64_t id, VslLiveString field, uint64_t offset, VslLiveString suffix) {
    return guard([&] { require(c); c->value.emplace_back(compose::AppendText{id,str(field),offset,str(suffix)}); });
}

VslLiveStatus vsl_live_publisher_create(const VslLiveSchema* s, uint64_t stream, uint64_t epoch,
                                        const VslLiveOptions* opts, VslLivePublisher** out) {
    return create(out,[&] {
        require(s);
        auto& o = options(opts);
        return live::Publisher(s->value,stream,epoch,checked_size(o.history_bytes),
                               static_cast<live::Encoding>(o.encoding),limits(o));
    });
}
void vsl_live_publisher_destroy(VslLivePublisher* p) { delete p; }
VslLiveStatus vsl_live_publisher_head(const VslLivePublisher* p, VslLiveAck* out) {
    return guard([&] { require(p && out); *out=ack(p->value.head()); });
}
VslLiveStatus vsl_live_publisher_history(const VslLivePublisher* p, uint64_t* budget, uint64_t* retained) {
    return guard([&] { require(p && budget && retained); *budget=p->value.history_budget(); *retained=p->value.retained_bytes(); });
}
VslLiveStatus vsl_live_publisher_publish(VslLivePublisher* p, const VslLiveChanges* c, uint64_t cursor, VslLivePacket** out) {
    return packet(out,[&] { require(p && c); return p->value.publish(c->value,cursor); });
}
VslLiveStatus vsl_live_publisher_checkpoint(const VslLivePublisher* p, VslLivePacket** out) {
    return packet(out,[&] { require(p); return p->value.checkpoint(); });
}
VslLiveStatus vsl_live_publisher_resume(const VslLivePublisher* p, VslLiveAck peer, uint64_t max_bytes,
                                       uint64_t max_packets, VslLiveResumeBatch** out) {
    return create(out,[&] {
        require(p);
        return p->value.resume(ack(peer),{checked_size(max_bytes),checked_size(max_packets)});
    });
}
void vsl_live_resume_destroy(VslLiveResumeBatch* b) { delete b; }
VslLiveStatus vsl_live_resume_info(const VslLiveResumeBatch* b, VslLiveResumeInfo* out) {
    return guard([&] {
        require(b && out);
        auto& v = b->value;
        *out = {ack(v.next),v.packets.size(),v.bytes,v.required_bytes,v.has_more,static_cast<u32>(v.reason)};
    });
}
VslLiveStatus vsl_live_resume_packet(const VslLiveResumeBatch* b, uint64_t index, VslLivePacket** out) {
    return create(out,[&] { require(b); return b->value.packets.at(checked_size(index)); });
}
VslLiveStatus vsl_live_packet_retain(const VslLivePacket* p, VslLivePacket** out) {
    return create(out,[&] { require(p); return p->value; });
}
void vsl_live_packet_destroy(VslLivePacket* p) { delete p; }
VslLiveStatus vsl_live_packet_bytes(const VslLivePacket* p, VslLiveBytes* out) {
    return guard([&] { require(p && out); *out={p->value->data(),p->value->size()}; });
}
VslLiveStatus vsl_live_packet_copy(const VslLivePacket* p, uint8_t* dst, size_t capacity, size_t* required) {
    return guard([&] { require(p); copy_to<u8>(*p->value,dst,capacity,required); });
}

VslLiveStatus vsl_live_replica_create(const VslLiveSchema* s, uint64_t stream, VslLiveReplica** out) {
    return create(out,[&] { require(s); return live::Replica(s->value,stream); });
}
void vsl_live_replica_destroy(VslLiveReplica* r) { delete r; }
VslLiveStatus vsl_live_replica_ack(const VslLiveReplica* r, VslLiveAck* out) {
    return guard([&] { require(r && out); *out=ack(r->value.ack()); });
}
VslLiveStatus vsl_live_replica_receive(VslLiveReplica* r, VslLiveBytes b, const uint64_t* hash, VslLiveReceiveResult* out) {
    return guard([&] { require(r && out); *out=result(r->value.receive_ex(bytes(b),expected_hash(hash))); });
}
VslLiveStatus vsl_live_replica_receive_observed(VslLiveReplica* r, VslLiveBytes b, const uint64_t* hash,
                                                VslLiveReceiveResult* out, VslLiveChangeFn on_change, void* ctx) {
    return guard([&] {
        require(r && out);
        live::FrameObserver obs;
        if (on_change) {
            obs = [on_change, ctx](const live::Frame& f) {
                VslLiveAck next_ack{f.stream, f.epoch, f.revision, f.cursor, f.target_hash};
                const uint32_t snap = f.snapshot ? 1u : 0u;
                std::vector<VslLiveInstance> inst_scratch;
                for (const auto& op : f.changes) {
                    VslLiveChange c{};
                    c.is_snapshot = snap;
                    if (const auto* sf = std::get_if<compose::SetField>(&op)) {
                        c.op = VSL_LIVE_OP_SET_FIELD;
                        c.id = sf->id;
                        c.field = {sf->field.data(), sf->field.size()};
                        c.value = scalar(sf->value);
                    } else if (const auto* rf = std::get_if<compose::ResetField>(&op)) {
                        c.op = VSL_LIVE_OP_RESET_FIELD;
                        c.id = rf->id;
                        c.field = {rf->field.data(), rf->field.size()};
                    } else if (const auto* sp = std::get_if<compose::Splice>(&op)) {
                        c.op = VSL_LIVE_OP_SPLICE;
                        c.list = {sp->list.data(), sp->list.size()};
                        c.start = sp->start;
                        c.remove_count = sp->remove;
                        inst_scratch.clear();
                        inst_scratch.reserve(sp->insert.size());
                        for (const auto& row : sp->insert) {
                            inst_scratch.push_back({row.id, {row.prototype.data(), row.prototype.size()}});
                        }
                        c.insert = inst_scratch.empty() ? nullptr : inst_scratch.data();
                        c.insert_count = inst_scratch.size();
                    } else if (const auto* mv = std::get_if<compose::Move>(&op)) {
                        c.op = VSL_LIVE_OP_MOVE;
                        c.id = mv->id;
                        c.list = {mv->list.data(), mv->list.size()};
                        c.target_index = mv->index;
                    } else if (const auto* ap = std::get_if<compose::AppendText>(&op)) {
                        c.op = VSL_LIVE_OP_APPEND_TEXT;
                        c.id = ap->id;
                        c.field = {ap->field.data(), ap->field.size()};
                        c.offset = ap->offset;
                        c.text = {ap->suffix.data(), ap->suffix.size()};
                    } else if (const auto* rr = std::get_if<compose::ReplaceRange>(&op)) {
                        c.op = VSL_LIVE_OP_REPLACE_RANGE;
                        c.id = rr->id;
                        c.field = {rr->field.data(), rr->field.size()};
                        c.offset = rr->offset;
                        c.erase_count = rr->remove;
                        c.text = {rr->text.data(), rr->text.size()};
                    } else if (const auto* ir = std::get_if<compose::InsertRange>(&op)) {
                        c.op = VSL_LIVE_OP_INSERT_RANGE;
                        c.id = ir->id;
                        c.field = {ir->field.data(), ir->field.size()};
                        c.offset = ir->offset;
                        c.text = {ir->text.data(), ir->text.size()};
                    } else if (const auto* er = std::get_if<compose::EraseRange>(&op)) {
                        c.op = VSL_LIVE_OP_ERASE_RANGE;
                        c.id = er->id;
                        c.field = {er->field.data(), er->field.size()};
                        c.offset = er->offset;
                        c.erase_count = er->remove;
                    }
                    on_change(ctx, &c, &next_ack);
                }
            };
        }
        *out = result(r->value.receive_observed(bytes(b), obs, expected_hash(hash)));
    });
}
VslLiveStatus vsl_live_replica_reset(VslLiveReplica* r, VslLiveBytes b, VslLiveAck expected,
                                    const uint64_t* hash, VslLiveReceiveResult* out) {
    return guard([&] { require(r && out); *out=result(r->value.reset_from_checkpoint(bytes(b),ack(expected),expected_hash(hash))); });
}
VslLiveStatus vsl_live_replica_ids(const VslLiveReplica* r, VslLiveString list, uint64_t* ids, size_t capacity, size_t* required) {
    return guard([&] { require(r); copy_to<u64>(r->value.view().ids(view(list)),ids,capacity,required); });
}
VslLiveStatus vsl_live_replica_get(VslLiveReplica* r, uint64_t id, VslLiveString field, VslLiveScalar* out) {
    return guard([&] {
        require(r && out);
        r->scratch = r->value.view().get(id,view(field));
        *out = scalar(r->scratch);
    });
}
VslLiveStatus vsl_live_replica_text_size(const VslLiveReplica* r, uint64_t id, VslLiveString field, uint64_t* out) {
    return guard([&] { require(r && out); *out=r->value.view().text_size(id,view(field)); });
}
VslLiveStatus vsl_live_replica_read_text(const VslLiveReplica* r, uint64_t id, VslLiveString field, uint64_t offset,
                                        char* dst, size_t capacity, size_t* written) {
    return guard([&] {
        require(r && written && (dst || !capacity));
        auto s = r->value.view().read_text(id,view(field),checked_size(offset),capacity);
        copy_to<char>(s,dst,capacity,written);
    });
}

VslLiveStatus vsl_live_writer_create(const VslLivePublisher* p, VslLiveWriter** out) {
    return create(out,[&] { require(p); return p->value.begin_checkpoint(); });
}
void vsl_live_writer_destroy(VslLiveWriter* w) { delete w; }
VslLiveStatus vsl_live_writer_state(const VslLiveWriter* w, VslLiveAck* target, uint64_t* pos, uint32_t* done) {
    return guard([&] { require(w && target && pos && done); *target=ack(w->value.target()); *pos=w->value.position(); *done=w->value.done(); });
}
VslLiveStatus vsl_live_writer_estimate(const VslLiveWriter* w, uint64_t max_bytes, uint64_t* out) {
    return guard([&] { require(w && out); *out=w->value.estimated_bytes(checked_size(max_bytes)); });
}
VslLiveStatus vsl_live_writer_next(VslLiveWriter* w, uint64_t max_bytes, VslLivePacket** out) {
    return packet(out,[&] { require(w); return w->value.next(checked_size(max_bytes)); });
}
VslLiveStatus vsl_live_reader_create(const VslLiveReplica* r, const VslLiveOptions* opts, VslLiveReader** out) {
    return create(out,[&] { require(r); return live::CheckpointReader(r->value,limits(options(opts))); });
}
void vsl_live_reader_destroy(VslLiveReader* r) { delete r; }
VslLiveStatus vsl_live_reader_state(const VslLiveReader* r, uint64_t* pos, uint32_t* complete) {
    return guard([&] { require(r && pos && complete); *pos=r->value.position(); *complete=r->value.complete(); });
}
VslLiveStatus vsl_live_reader_append(VslLiveReader* r, VslLiveBytes b, VslLiveReceiveResult* out) {
    return guard([&] { require(r && out); *out=result(r->value.append(bytes(b))); });
}
VslLiveStatus vsl_live_reader_finish(VslLiveReader* r, VslLiveReplica* replica, uint32_t authoritative, VslLiveReceiveResult* out) {
    return guard([&] {
        require(r && replica && out && authoritative<=1);
        *out=result(r->value.finish(replica->value,authoritative!=0));
    });
}
}
