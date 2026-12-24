#include "window_bridge.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace w = vsl::window;
using namespace vsl::window_c;
using namespace vsl::live_c;
struct VslWindow { w::Window value; };
struct VslWindowBatch { w::Batch value; };
struct VslWindowTextReader { w::TextReader value; };
struct VslWindowDecoder { w::Decoder value; };

namespace {
static_assert(static_cast<uint32_t>(w::Status::BudgetExceeded) == VSL_WINDOW_BUDGET_EXCEEDED);
static_assert(static_cast<uint32_t>(w::Kind::Invalidate) == VSL_WINDOW_INVALIDATE);
VslWindowStatus status(w::Status s) { return static_cast<uint32_t>(s); }
VslWindowPosition position(w::Subscription p) { return {identity(p.identity),p.revision,p.source,p.tail}; }
w::Subscription position(VslWindowPosition p) { return {identity(p.identity),p.revision,p.source,p.tail}; }
VslWindowCursor cursor(w::Cursor c) { return {identity(c.identity),c.revision,c.order}; }
w::Cursor cursor(VslWindowCursor c) { return {identity(c.identity),c.revision,c.order}; }
w::TextReference ref(VslWindowTextRef r) { return {identity(r.identity),r.id,r.revision,r.bytes,r.hash}; }
VslWindowRecord record(const w::Record& r) {
    VslWindowRecord result{r.id,r.order,r.revision,{r.text.data(),r.text.size()}, {}};
    if (r.reference) {
        const auto& x = *r.reference;
        result.reference = {identity(x.identity),x.id,x.revision,x.bytes,x.hash};
    }
    return result;
}
template<class H> VslLiveStatus find_record(const H* h, uint64_t id, VslWindowRecord* out) {
    return guard([&] {
        require(h && out);
        auto r = h->value.find(id);
        if (!r) throw Failure{VSL_LIVE_NOT_FOUND,"unknown window record"};
        *out = record(*r);
    });
}
template<class H, class F>
VslLiveStatus fetch(const VslTimeline* h, VslWindowStatus* s, H** out, F make) {
    return guard([&] {
        require(out != nullptr);
        *out = nullptr;
        require(h && s);
        try {
            *out = new H{make()};
            *s = VSL_WINDOW_APPLIED;
        } catch (const w::CursorError& e) { *s = status(e.status); }
    });
}
VslLiveStatus ranges(const VslWindow* h, bool gaps, VslWindowRange* dst, size_t cap, size_t* required) {
    return guard([&] {
        require(h && required && (dst || !cap));
        auto list = gaps ? h->value.gaps() : h->value.ranges();
        *required = list.size();
        if (cap < list.size()) throw Failure{VSL_LIVE_BUFFER_TOO_SMALL,"insufficient range capacity"};
        for (auto r : list) *dst++ = {r.first,r.last};
    });
}
}

extern "C" {
uint32_t vsl_window_abi_version(void) { return VSL_WINDOW_ABI_VERSION; }
VslLiveStatus vsl_timeline_create(VslWindowIdentity id, size_t history, size_t limit, VslTimeline** out) {
    return output(out,[&] { return w::Timeline(identity(id),history,limit); });
}
void vsl_timeline_destroy(VslTimeline* h) { delete h; }
VslLiveStatus vsl_timeline_position(const VslTimeline* h, VslWindowPosition* out) {
    return guard([&] { require(h && out); *out = position(h->value.follow_tail()); });
}
VslLiveStatus vsl_timeline_append(VslTimeline* h, uint64_t id, uint64_t order, VslLiveString text, uint64_t src) {
    return guard([&] { require(h); h->value.append(id,order,str(text),src); });
}
VslLiveStatus vsl_timeline_revise(VslTimeline* h, uint64_t id, VslLiveString text, uint64_t src) {
    return guard([&] { require(h); h->value.revise(id,str(text),src); });
}
VslLiveStatus vsl_timeline_erase(VslTimeline* h, uint64_t id, uint64_t src) {
    return guard([&] { require(h); h->value.erase(id,src); });
}
VslLiveStatus vsl_timeline_append_text(VslTimeline* h, uint64_t id, uint64_t off, VslLiveString text, uint64_t src) {
    return guard([&] { require(h); h->value.append_text(id,off,view(text),src); });
}
VslLiveStatus vsl_timeline_find(const VslTimeline* h, uint64_t id, VslWindowRecord* out) {
    return find_record(h,id,out);
}
VslLiveStatus vsl_timeline_latest(const VslTimeline* h, size_t count, VslWindowPage** out) {
    return output(out,[&] { require(h); return h->value.latest(count); });
}
VslLiveStatus vsl_timeline_around(const VslTimeline* h, uint64_t id, size_t l, size_t r, VslWindowPage** out) {
    return output(out,[&] { require(h); return h->value.around(id,l,r); });
}
VslLiveStatus vsl_timeline_seek(const VslTimeline* h, uint64_t key, size_t l, size_t r, VslWindowPage** out) {
    return output(out,[&] { require(h); return h->value.seek(key,l,r); });
}
VslLiveStatus vsl_timeline_before(const VslTimeline* h, VslWindowCursor c, size_t n, VslWindowStatus* s, VslWindowPage** out) {
    return fetch(h,s,out,[&] { return h->value.before(cursor(c),n); });
}
VslLiveStatus vsl_timeline_after(const VslTimeline* h, VslWindowCursor c, size_t n, VslWindowStatus* s, VslWindowPage** out) {
    return fetch(h,s,out,[&] { return h->value.after(cursor(c),n); });
}
VslLiveStatus vsl_timeline_refresh(const VslTimeline* h, const VslWindowPage* p, VslWindowStatus* s, VslWindowPage** out) {
    return fetch(h,s,out,[&] { require(p); return h->value.refresh(p->value); });
}
VslLiveStatus vsl_timeline_expire_before(VslTimeline* h, uint64_t revision) {
    return guard([&] { require(h); h->value.expire_before(revision); });
}
VslLiveStatus vsl_timeline_resume(const VslTimeline* h, VslWindowPosition p, size_t bytes_limit, size_t count,
                                 const VslWindowRange* interest, VslWindowBatch** out) {
    return output(out,[&] {
        require(h);
        std::optional<w::Range> range;
        if (interest) range = w::Range{interest->first,interest->last};
        return h->value.resume(position(p),bytes_limit,count,range);
    });
}
void vsl_window_batch_destroy(VslWindowBatch* h) { delete h; }
VslLiveStatus vsl_window_batch_info(const VslWindowBatch* h, VslWindowBatchInfo* out) {
    return guard([&] {
        require(h && out);
        const auto& b = h->value;
        *out = {position(b.next),b.packets.size(),b.bytes,b.required_bytes,b.has_more,status(b.status)};
    });
}
VslLiveStatus vsl_window_batch_packet(const VslWindowBatch* h, size_t index, VslLivePacket** out) {
    return output(out,[&] { require(h); return h->value.packets.at(index); });
}
void vsl_window_page_destroy(VslWindowPage* h) { delete h; }
VslLiveStatus vsl_window_page_info(const VslWindowPage* h, VslWindowPageInfo* out) {
    return guard([&] {
        require(h && out);
        const auto& p = h->value;
        *out = {position(p.position()),{p.coverage.first,p.coverage.last},cursor(p.before()),cursor(p.after()),
                p.records.size(),p.offset,static_cast<uint32_t>(p.kind)};
    });
}
VslLiveStatus vsl_window_page_at(const VslWindowPage* h, size_t index, VslWindowRecord* out) {
    return guard([&] { require(h && out); *out = record(h->value.records.at(index)); });
}
VslLiveStatus vsl_window_page_digest(const VslWindowPage* h, uint64_t* out) {
    return guard([&] { require(h && out); *out = w::digest(h->value); });
}
VslLiveStatus vsl_window_page_encode(const VslWindowPage* h, VslLivePacket** out) {
    return output(out,[&] { require(h); return w::encode(h->value); });
}
VslLiveStatus vsl_window_page_decode(VslLiveBytes b, VslWindowPage** out) {
    return output(out,[&] { return w::decode(bytes(b)); });
}
VslLiveStatus vsl_window_decoder_create(VslWindowDecoder** out) {
    return output(out,[] { return w::Decoder{}; });
}
void vsl_window_decoder_destroy(VslWindowDecoder* h) { delete h; }
VslLiveStatus vsl_window_decoder_reset(VslWindowDecoder* h) {
    return guard([&] { require(h); h->value.reset(); });
}
VslLiveStatus vsl_window_decoder_feed(VslWindowDecoder* h, VslLiveBytes b, size_t* consumed, VslWindowPage** out) {
    return guard([&] {
        require(out);
        *out = nullptr;
        require(h && consumed);
        *consumed = 0;
        auto input = bytes(b);
        auto next = h->value.feed(input);
        *consumed = b.size - input.size();
        if (next) {
            auto page = std::make_unique<VslWindowPage>();
            page->value = std::move(*next);
            *out = page.release();
        }
    });
}
VslLiveStatus vsl_window_create(VslWindowIdentity id, size_t records, size_t limit, VslWindow** out) {
    return output(out,[&] { return w::Window(identity(id),{records,limit}); });
}
void vsl_window_destroy(VslWindow* h) { delete h; }
VslLiveStatus vsl_window_position(const VslWindow* h, VslWindowPosition* out) {
    return guard([&] { require(h && out); *out = position(h->value.position()); });
}
VslLiveStatus vsl_window_usage(const VslWindow* h, size_t* n, size_t* size, uint32_t* complete) {
    return guard([&] {
        require(h && n && size && complete);
        *n = h->value.size();
        *size = h->value.resident_bytes();
        *complete = h->value.complete();
    });
}
VslLiveStatus vsl_window_merge(VslWindow* h, const VslWindowPage* p, VslWindowStatus* out) {
    return guard([&] { require(h && p && out); *out = status(h->value.merge(p->value)); });
}
VslLiveStatus vsl_window_reset(VslWindow* h, const VslWindowPage* p, VslWindowStatus* out) {
    return guard([&] { require(h && p && out); *out = status(h->value.reset(p->value)); });
}
VslLiveStatus vsl_window_reset_authoritative(VslWindow* h, const VslWindowPage* p, VslWindowPosition old, VslWindowStatus* out) {
    return guard([&] { require(h && p && out); *out = status(h->value.reset_authoritative(p->value,position(old))); });
}
VslLiveStatus vsl_window_find(const VslWindow* h, uint64_t id, VslWindowRecord* out) { return find_record(h,id,out); }
VslLiveStatus vsl_window_pin(VslWindow* h, uint64_t id) { return guard([&] { require(h); h->value.pin(id); }); }
VslLiveStatus vsl_window_unpin(VslWindow* h) { return guard([&] { require(h); h->value.unpin(); }); }
VslLiveStatus vsl_window_evict(VslWindow* h, VslWindowRange r) {
    return guard([&] { require(h); h->value.evict({r.first,r.last}); });
}
VslLiveStatus vsl_window_ranges(const VslWindow* h, VslWindowRange* dst, size_t cap, size_t* required) {
    return ranges(h,false,dst,cap,required);
}
VslLiveStatus vsl_window_gaps(const VslWindow* h, VslWindowRange* dst, size_t cap, size_t* required) {
    return ranges(h,true,dst,cap,required);
}
VslLiveStatus vsl_window_snapshot(const VslWindow* h, VslWindowRange r, VslWindowPage** out) {
    return output(out,[&] { require(h); return h->value.snapshot({r.first,r.last}); });
}
VslLiveStatus vsl_timeline_read_chunk(const VslTimeline* h, VslWindowTextRef r, uint64_t off, size_t n,
                                     VslWindowStatus* s, VslLivePacket** out) {
    return fetch(h,s,out,[&] { return h->value.read_chunk(ref(r),off,n); });
}
VslLiveStatus vsl_window_text_reader_create(VslWindowTextRef r, VslWindowTextReader** out) {
    return output(out,[&] { return w::TextReader(ref(r)); });
}
void vsl_window_text_reader_destroy(VslWindowTextReader* h) { delete h; }
VslLiveStatus vsl_window_text_reader_append(VslWindowTextReader* h, VslLiveBytes b, VslWindowStatus* out) {
    return guard([&] { require(h && out); *out = status(h->value.append(bytes(b))); });
}
VslLiveStatus vsl_window_text_reader_progress(const VslWindowTextReader* h, uint64_t* off, uint32_t* complete) {
    return guard([&] { require(h && off && complete); *off = h->value.offset(); *complete = h->value.complete(); });
}
VslLiveStatus vsl_window_text_reader_text(const VslWindowTextReader* h, VslLiveString* out) {
    return guard([&] {
        require(h && out && h->value.complete());
        auto text = h->value.text();
        *out = {text.data(),text.size()};
    });
}
}
