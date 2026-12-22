#include <vsl/vsl_window_c.h>
#ifdef VSL_WINDOW_C_HAS_CACHE
#include <vsl/vsl_window_cache_c.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s (%s)\n", __LINE__, #x, vsl_live_last_error()); abort(); } } while (0)
#define OK(x) CHECK((x) == VSL_LIVE_OK)
#define STR(x) ((VslLiveString){(x), sizeof(x)-1})
static const VslWindowIdentity identity = {7,2,3,4,5};

#ifdef VSL_WINDOW_C_HAS_CACHE
static int32_t fill(void* ctx, uint64_t offset, char* dst, size_t n) {
    if (!ctx && offset) return 0;
    memset(dst,offset ? 'x' : 'y',n);
    return 1;
}
static void cache_test(VslWindowPage* page) {
    VslWindowCacheOptions c;
    VslWindowCache* h = NULL;
    VslWindowPage* q = NULL;
    uint32_t stored;
    uint64_t bytes, entries;
    char buf[2];
    CHECK(vsl_window_cache_options_init(&c,1) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_window_cache_options_init(&c,sizeof c));
    c.path = STR(":memory:"); c.host = STR("host"); c.user = STR("user"); c.subscription = STR("sub");
    ++c.version;
    CHECK(vsl_window_cache_open(&c,identity,&h) == VSL_LIVE_UNSUPPORTED_VERSION && !h);
    --c.version;
    OK(vsl_window_cache_open(&c,identity,&h));
    OK(vsl_window_cache_store(h,-1,page,1,&stored)); CHECK(stored);
    OK(vsl_window_cache_load(h,-1,1,&q)); vsl_window_page_destroy(q);
    OK(vsl_window_cache_latest(h,&q)); vsl_window_page_destroy(q);
    OK(vsl_window_cache_store_text(h,2,1,STR("ab"),&stored)); CHECK(stored);
    OK(vsl_window_cache_store_stream(h,2,2,65537,fill,NULL,&stored)); CHECK(!stored);
    OK(vsl_window_cache_read_text(h,2,1,0,buf,2)); CHECK(!memcmp(buf,"ab",2));
    OK(vsl_window_cache_store_stream(h,2,2,65537,fill,h,&stored)); CHECK(stored);
    OK(vsl_window_cache_read_text(h,2,2,65535,buf,2)); CHECK(!memcmp(buf,"yx",2));
    CHECK(vsl_window_cache_read_text(h,2,1,0,buf,2) == VSL_LIVE_NOT_FOUND);
    OK(vsl_window_cache_usage(h,&bytes,&entries)); CHECK(bytes > 65537 && entries == 2);
    OK(vsl_window_cache_clear(h));
    CHECK(vsl_window_cache_latest(h,&q) == VSL_LIVE_NOT_FOUND && !q);
    vsl_window_cache_destroy(h);
}
#endif

static void text_test(VslTimeline* t, VslWindowTextRef ref) {
    VslWindowTextReader* reader;
    VslLivePacket* p;
    VslLiveBytes b;
    VslLiveString text;
    VslWindowStatus s;
    uint64_t offset = 0;
    uint32_t done = 0;
    CHECK(ref.id == 2 && ref.bytes == 5);
    OK(vsl_window_text_reader_create(ref,&reader));
    CHECK(vsl_window_text_reader_text(reader,&text) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_timeline_read_chunk(t,ref,2,2,&s,&p)); CHECK(s == VSL_WINDOW_APPLIED && p);
    OK(vsl_live_packet_bytes(p,&b));
    OK(vsl_window_text_reader_append(reader,b,&s)); CHECK(s == VSL_WINDOW_GAP);
    --b.size;
    OK(vsl_window_text_reader_append(reader,b,&s)); CHECK(s == VSL_WINDOW_CONFLICT);
    vsl_live_packet_destroy(p);
    while (!done) {
        OK(vsl_timeline_read_chunk(t,ref,offset,2,&s,&p)); CHECK(s == VSL_WINDOW_APPLIED && p);
        OK(vsl_live_packet_bytes(p,&b));
        OK(vsl_window_text_reader_append(reader,b,&s)); CHECK(s == VSL_WINDOW_APPLIED);
        OK(vsl_window_text_reader_append(reader,b,&s)); CHECK(s == VSL_WINDOW_DUPLICATE);
        OK(vsl_window_text_reader_progress(reader,&offset,&done));
        vsl_live_packet_destroy(p);
    }
    OK(vsl_window_text_reader_text(reader,&text)); CHECK(text.size == 5 && !memcmp(text.data,"ab\0cd",5));
    vsl_window_text_reader_destroy(reader);
    OK(vsl_timeline_append_text(t,2,5,STR("e"),3));
    OK(vsl_timeline_read_chunk(t,ref,0,2,&s,&p)); CHECK(s == VSL_WINDOW_STALE && !p);
}

int main(void) {
    VslTimeline *t, *fork;
    VslWindow* w;
    VslWindowPage *page, *other, *q;
    VslWindowPageInfo info, first;
    VslWindowBatch* batch;
    VslWindowBatchInfo result;
    VslWindowPosition pos;
    VslWindowRange ranges[2], interest = {1,1};
    VslWindowRecord row;
    VslWindowDecoder* decoder;
    VslWindowStatus s;
    VslLivePacket* packet;
    VslLiveBytes b;
    size_t n, used;
    uint32_t complete;
    uint64_t hash, copy;
    CHECK(vsl_window_abi_version() == VSL_WINDOW_ABI_VERSION);
    OK(vsl_timeline_create(identity,65536,3,&t));
    OK(vsl_window_create(identity,16,65536,&w));
    CHECK(vsl_timeline_append(t,1,1,(VslLiveString){NULL,1},1) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_timeline_append(t,1,1,STR("a"),1));
    OK(vsl_timeline_append(t,2,2,STR("ab\0cd"),2));
    OK(vsl_timeline_latest(t,1,&page));
    OK(vsl_window_page_info(page,&first)); CHECK(first.count == 1 && first.position.revision == 2);
    OK(vsl_window_page_encode(page,&packet));
    OK(vsl_live_packet_bytes(packet,&b));
    OK(vsl_window_decoder_create(&decoder));
    OK(vsl_window_decoder_feed(decoder,(VslLiveBytes){b.data,5},&used,&q)); CHECK(!q && used == 5);
    OK(vsl_window_decoder_feed(decoder,(VslLiveBytes){b.data+5,b.size-5},&used,&q)); CHECK(q && used == b.size-5);
    vsl_live_packet_destroy(packet);
    OK(vsl_window_decoder_reset(decoder)); vsl_window_decoder_destroy(decoder);
    OK(vsl_window_page_digest(page,&hash)); OK(vsl_window_page_digest(q,&copy)); CHECK(hash == copy);
    OK(vsl_window_merge(w,q,&s)); CHECK(s == VSL_WINDOW_APPLIED);
    vsl_window_page_destroy(q);
    OK(vsl_window_merge(w,page,&s)); CHECK(s == VSL_WINDOW_DUPLICATE);
    CHECK(vsl_window_gaps(w,NULL,0,&n) == VSL_LIVE_BUFFER_TOO_SMALL && n == 1);
    OK(vsl_window_gaps(w,ranges,2,&n)); CHECK(ranges[0].first == 1 && ranges[0].last == 1);
    OK(vsl_timeline_before(t,first.before,1,&s,&other)); CHECK(s == VSL_WINDOW_APPLIED);
    OK(vsl_window_merge(w,other,&s)); CHECK(s == VSL_WINDOW_APPLIED);
    OK(vsl_window_page_info(other,&info));
    OK(vsl_timeline_after(t,info.after,1,&s,&q)); CHECK(s == VSL_WINDOW_APPLIED); vsl_window_page_destroy(q);
    OK(vsl_window_usage(w,&n,&used,&complete)); CHECK(n == 2 && used && complete);
    OK(vsl_window_ranges(w,ranges,2,&n)); CHECK(n == 1);
    OK(vsl_window_snapshot(w,ranges[0],&q));
#ifdef VSL_WINDOW_C_HAS_CACHE
    cache_test(q);
#endif
    vsl_window_page_destroy(q);
    OK(vsl_timeline_create(identity,65536,3,&fork));
    OK(vsl_timeline_append(fork,1,1,STR("x"),1));
    OK(vsl_timeline_append(fork,2,2,STR("ab\0cd"),2));
    OK(vsl_timeline_around(fork,1,0,1,&q));
    OK(vsl_window_reset(w,q,&s)); CHECK(s == VSL_WINDOW_CONFLICT);
    OK(vsl_window_position(w,&pos)); ++pos.revision;
    OK(vsl_window_reset_authoritative(w,q,pos,&s)); CHECK(s == VSL_WINDOW_CONFLICT);
    --pos.revision;
    OK(vsl_window_reset_authoritative(w,q,pos,&s)); CHECK(s == VSL_WINDOW_APPLIED);
    vsl_window_page_destroy(q); vsl_timeline_destroy(fork);
    OK(vsl_window_reset_authoritative(w,other,pos,&s)); CHECK(s == VSL_WINDOW_APPLIED);
    OK(vsl_window_merge(w,page,&s)); CHECK(s == VSL_WINDOW_APPLIED);
    OK(vsl_window_pin(w,1)); OK(vsl_window_unpin(w));
    OK(vsl_window_find(w,2,&row)); text_test(t,row.reference);
    OK(vsl_timeline_position(t,&pos)); CHECK(pos.revision == 3);
    OK(vsl_timeline_resume(t,first.position,1,1,&interest,&batch));
    OK(vsl_window_batch_info(batch,&result)); CHECK(result.status == VSL_WINDOW_BUDGET_EXCEEDED && result.required_bytes);
    vsl_window_batch_destroy(batch);
    OK(vsl_timeline_resume(t,first.position,65536,1,&interest,&batch));
    OK(vsl_window_batch_info(batch,&result)); CHECK(result.count == 1 && result.next.revision == 3);
    OK(vsl_window_batch_packet(batch,0,&packet)); vsl_window_batch_destroy(batch);
    OK(vsl_live_packet_bytes(packet,&b)); OK(vsl_window_page_decode(b,&q)); vsl_live_packet_destroy(packet);
    OK(vsl_window_page_info(q,&info)); CHECK(info.kind == VSL_WINDOW_INVALIDATE);
    OK(vsl_window_merge(w,q,&s)); CHECK(s == VSL_WINDOW_APPLIED); vsl_window_page_destroy(q);
    CHECK(vsl_window_find(w,2,&row) == VSL_LIVE_NOT_FOUND);
    OK(vsl_timeline_refresh(t,page,&s,&q)); CHECK(s == VSL_WINDOW_APPLIED);
    OK(vsl_window_page_at(q,0,&row)); CHECK(row.reference.bytes == 6);
    OK(vsl_window_merge(w,q,&s)); CHECK(s == VSL_WINDOW_APPLIED); vsl_window_page_destroy(q);
    OK(vsl_window_evict(w,interest));
    OK(vsl_timeline_expire_before(t,3));
    OK(vsl_timeline_before(t,first.before,1,&s,&q)); CHECK(s == VSL_WINDOW_EXPIRED && !q);
    OK(vsl_timeline_revise(t,1,STR("b"),4)); OK(vsl_timeline_find(t,1,&row)); CHECK(row.text.data[0] == 'b');
    OK(vsl_timeline_erase(t,1,5));
    OK(vsl_timeline_seek(t,1,0,1,&q)); vsl_window_page_destroy(q);
    vsl_window_page_destroy(page); vsl_window_page_destroy(other);
    vsl_window_destroy(w); vsl_timeline_destroy(t);
    return 0;
}
