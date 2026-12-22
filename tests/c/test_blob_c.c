#include <vsl/vsl_blob_c.h>
#include <vsl/vsl_c.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s (%s)\n",__LINE__,#x,vsl_live_last_error()); exit(1); } } while (0)
#define OK(x) CHECK((x) == VSL_LIVE_OK)
#define STR(s) ((VslLiveString){s,sizeof(s)-1})
#define BYTES(s) ((VslLiveBytes){(const uint8_t*)(s),sizeof(s)-1})

static void expect_data(const VslBlobReader* reader) {
    VslBlobRef r;
    uint8_t bytes[4];
    uint32_t valid;
    OK(vsl_blob_reader_ref(reader,&r));
    CHECK(r.size == 4);
    OK(vsl_blob_reader_verify(reader,2,&valid));
    CHECK(valid);
    OK(vsl_blob_reader_read_at(reader,0,bytes,sizeof(bytes)));
    CHECK(!memcmp(bytes,"a\0bc",4));
}

static void memory_test(void) {
    VslBlobReader *reader, *invalid;
    VslBlobView *view, *slice;
    VslBlobWriter* writer;
    VslLiveBytes bytes;
    uint64_t n;
    uint8_t raw[] = {1,0,2,3};
    CHECK(vsl_blob_abi_version() == VSL_BLOB_ABI_VERSION);
    CHECK(vsl_blob_reader_from_bytes((VslLiveBytes){NULL,1},&reader) == VSL_LIVE_INVALID_ARGUMENT && !reader);
    OK(vsl_blob_reader_from_bytes((VslLiveBytes){raw,4},&reader));
    raw[2] = 0;
    CHECK(vsl_blob_reader_try_view(reader,UINT64_MAX,2,&view) == VSL_LIVE_INVALID_ARGUMENT && !view);
    CHECK(vsl_blob_reader_read_at(reader,1,raw,SIZE_MAX) == VSL_LIVE_INVALID_ARGUMENT);
    CHECK(vsl_blob_reader_read_at(reader,0,NULL,1) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_blob_reader_read_at(reader,4,NULL,0));
    OK(vsl_blob_reader_try_view(reader,0,4,&view));
    CHECK(view);
    vsl_blob_reader_destroy(reader);
    CHECK(vsl_blob_view_slice(view,3,2,&slice) == VSL_LIVE_INVALID_ARGUMENT && !slice);
    OK(vsl_blob_view_slice(view,1,2,&slice));
    vsl_blob_view_destroy(view);
    OK(vsl_blob_view_bytes(slice,&bytes));
    CHECK(bytes.size == 2 && !bytes.data[0] && bytes.data[1] == 2);
    vsl_blob_view_destroy(slice);

    OK(vsl_blob_writer_memory(4,&writer));
    OK(vsl_blob_writer_append(writer,BYTES("a\0")));
    CHECK(vsl_blob_writer_append(writer,BYTES("bcd")) == VSL_LIVE_LIMIT);
    OK(vsl_blob_writer_size(writer,&n));
    CHECK(n == 2);
    OK(vsl_blob_writer_append(writer,BYTES("bc")));
    OK(vsl_blob_writer_finish(writer,&reader));
    CHECK(vsl_blob_writer_finish(writer,&invalid) == VSL_LIVE_INVALID_ARGUMENT && !invalid);
    CHECK(vsl_blob_writer_append(writer,BYTES("")) == VSL_LIVE_INVALID_ARGUMENT);
    vsl_blob_writer_destroy(writer);
    expect_data(reader);
    vsl_blob_reader_destroy(reader);
}

static void live_test(void) {
    const char text[] = "Task : Row { content = \"default\" }";
    VslModel* model = vsl_model_parse_text(text,sizeof(text)-1,NULL);
    VslLiveSchema* schema;
    VslLivePublisher* p;
    VslLiveReplica* r;
    VslLiveChanges* changes;
    VslLivePacket* packet;
    VslLiveBytes bytes;
    VslLiveReceiveResult result;
    VslLiveInstance row = {23,STR("Task")};
    VslLiveScalar value = {VSL_LIVE_STRING,0,0,STR("a\0bc")};
    VslBlobReader* reader;
    OK(vsl_live_schema_from_model(model,&schema));
    vsl_model_destroy(model);
    OK(vsl_live_changes_create(&changes));
    OK(vsl_live_changes_splice(changes,STR("list"),0,0,&row,1));
    OK(vsl_live_changes_set(changes,23,STR("content"),value));
    OK(vsl_live_publisher_create(schema,7,3,NULL,&p));
    OK(vsl_live_replica_create(schema,7,&r));
    OK(vsl_live_publisher_publish(p,changes,10,&packet));
    vsl_live_packet_destroy(packet);
    OK(vsl_live_publisher_checkpoint(p,&packet));
    OK(vsl_live_packet_bytes(packet,&bytes));
    OK(vsl_live_replica_receive(r,bytes,NULL,&result));
    CHECK(result.delivery == VSL_LIVE_APPLIED);
    vsl_live_packet_destroy(packet);
    OK(vsl_blob_reader_from_replica(vsl_live_replica_view(r),23,STR("content"),&reader));
    vsl_live_publisher_destroy(p);
    vsl_live_replica_destroy(r);
    expect_data(reader);
    vsl_blob_reader_destroy(reader);
#ifdef VSL_BLOB_C_HAS_STORAGE
    VslBlobStore* store;
    VslStoragePublisher* pub;
    VslStorageReplica* rep;
    VslStorageOptions a, b;
    VslBlobRef recovered;
    OK(vsl_storage_options_init(&a,sizeof(a)));
    a.stream = 7;
    a.epoch = 3;
    a.host = STR("host");
    a.user = STR("user");
    a.subscription = STR("tasks");
    a.path = STR("pub.sqlite");
    b = a;
    b.path = STR("rep.sqlite");
    OK(vsl_blob_store_open(STR("checkpoints"),NULL,&store));
    OK(vsl_blob_storage_publisher_open(&a,schema,NULL,store,2,0,&pub));
    OK(vsl_blob_storage_replica_open(&b,schema,NULL,store,2,0,&rep));
    vsl_blob_store_destroy(store);
    OK(vsl_storage_publisher_publish(pub,changes,10,STR("op"),&packet));
    vsl_live_packet_destroy(packet);
    OK(vsl_storage_publisher_checkpoint_packet(pub,&packet));
    OK(vsl_live_packet_bytes(packet,&bytes));
    OK(vsl_storage_replica_receive(rep,bytes,&result));
    CHECK(result.delivery == VSL_LIVE_APPLIED);
    vsl_live_packet_destroy(packet);
    OK(vsl_storage_publisher_checkpoint(pub,256));
    OK(vsl_storage_replica_checkpoint(rep,256));
    vsl_storage_publisher_destroy(pub);
    vsl_storage_replica_destroy(rep);
    OK(vsl_blob_store_open(STR("checkpoints"),NULL,&store));
    OK(vsl_blob_storage_publisher_open(&a,schema,NULL,store,2,1,&pub));
    OK(vsl_blob_storage_replica_open(&b,schema,NULL,store,2,0,&rep));
    vsl_blob_store_destroy(store);
    OK(vsl_blob_reader_from_publisher(pub,23,STR("content"),&reader));
    vsl_storage_publisher_destroy(pub);
    OK(vsl_blob_reader_ref(reader,&recovered));
    CHECK(recovered.id && recovered.revision);
    expect_data(reader);
    vsl_blob_reader_destroy(reader);
    OK(vsl_blob_reader_from_replica(vsl_storage_replica_view(rep),23,STR("content"),&reader));
    vsl_storage_replica_destroy(rep);
    OK(vsl_blob_reader_ref(reader,&recovered));
    CHECK(recovered.id && recovered.revision);
    expect_data(reader);
    vsl_blob_reader_destroy(reader);
#endif
    vsl_live_changes_destroy(changes);
    vsl_live_schema_destroy(schema);
}

#ifdef VSL_BLOB_C_HAS_STORE
static void store_test(void) {
    VslBlobStoreOptions options;
    VslBlobStore* store;
    VslBlobWriter* writer;
    VslBlobReader* reader;
    VslBlobView* view;
    VslBlobRef ref;
    VslLiveBytes bytes;
    uint32_t erased;
    OK(vsl_blob_store_options_init(&options,sizeof(options)));
    options.version++;
    CHECK(vsl_blob_store_open(STR("segments"),&options,&store) == VSL_LIVE_UNSUPPORTED_VERSION && !store);
    CHECK(vsl_blob_store_open(STR("bad\0dir"),NULL,&store) == VSL_LIVE_INVALID_ARGUMENT && !store);
    OK(vsl_blob_store_open(STR("segments"),NULL,&store));
    OK(vsl_blob_store_stage(store,&writer));
    OK(vsl_blob_writer_append(writer,BYTES("a\0")));
    OK(vsl_blob_writer_checkpoint(writer,&ref));
    CHECK(ref.size == 2);
    vsl_blob_writer_destroy(writer);
    OK(vsl_blob_store_resume(store,ref,&writer));
    vsl_blob_store_destroy(store);
    OK(vsl_blob_writer_append(writer,BYTES("bc")));
    OK(vsl_blob_writer_finish(writer,&reader));
    vsl_blob_writer_destroy(writer);
    expect_data(reader);
    OK(vsl_blob_reader_ref(reader,&ref));
    OK(vsl_blob_reader_try_view(reader,1,2,&view));
    vsl_blob_reader_destroy(reader);
    if (view) {
        OK(vsl_blob_view_bytes(view,&bytes));
        CHECK(bytes.size == 2 && !memcmp(bytes.data,"\0b",2));
        vsl_blob_view_destroy(view);
    }
    options.version--;
    options.use_mmap = 0;
    OK(vsl_blob_store_open(STR("segments"),&options,&store));
    OK(vsl_blob_store_reader(store,ref,&reader));
    OK(vsl_blob_reader_try_view(reader,1,2,&view));
    CHECK(!view);
    expect_data(reader);
    vsl_blob_reader_destroy(reader);
    OK(vsl_blob_store_erase(store,ref,&erased));
    CHECK(erased);
    OK(vsl_blob_store_stage(store,&writer));
    OK(vsl_blob_writer_append(writer,BYTES("unused")));
    OK(vsl_blob_writer_checkpoint(writer,&ref));
    vsl_blob_writer_destroy(writer);
    OK(vsl_blob_store_discard(store,ref.id,&erased));
    CHECK(erased);
    OK(vsl_blob_store_begin(store,&writer));
    CHECK(vsl_blob_writer_checkpoint(writer,&ref) == VSL_LIVE_INVALID_ARGUMENT);
    vsl_blob_writer_destroy(writer);
    vsl_blob_store_destroy(store);
}
#endif

#ifdef VSL_BLOB_C_HAS_WINDOW
static VslLiveStatus fetch_from_timeline(void* user, VslWindowTextRef ref, uint64_t offset, size_t count, VslLivePacket** out) {
    VslWindowStatus status = VSL_WINDOW_CONFLICT;
    VslLiveStatus st = vsl_timeline_read_chunk((const VslTimeline*)user,ref,offset,count,&status,out);
    if (st != VSL_LIVE_OK) return st;
    return status == VSL_WINDOW_APPLIED ? VSL_LIVE_OK : VSL_LIVE_INVALID_FRAME;
}
static void window_test(void) {
    VslWindowIdentity identity = {1,2,3,4,5};
    VslTimeline* timeline;
    VslWindowRecord record;
    VslWindowStatus status;
    VslBlobReader *reader, *snapshot;
    VslBlobWriter* writer;
    OK(vsl_timeline_create(identity,4096,1,&timeline));
    OK(vsl_blob_reader_from_bytes(BYTES("a\0bc"),&reader));
    OK(vsl_blob_timeline_append(timeline,2,1,reader,1));
    vsl_blob_reader_destroy(reader);
    OK(vsl_blob_reader_from_timeline(timeline,2,&snapshot));
    OK(vsl_timeline_find(timeline,2,&record));
    OK(vsl_blob_writer_memory(4,&writer));
    OK(vsl_blob_writer_bind_window(writer,record.reference));
    CHECK(vsl_blob_writer_append(writer,BYTES("x")) == VSL_LIVE_INVALID_ARGUMENT);
    CHECK(vsl_blob_writer_finish(writer,&reader) == VSL_LIVE_INVALID_ARGUMENT && !reader);
    for (size_t i = 0; i < 4; i += 2) {
        VslLivePacket* packet;
        VslBlobView* view;
        VslLiveBytes bytes;
        OK(vsl_timeline_read_chunk(timeline,record.reference,i,2,&status,&packet));
        CHECK(status == VSL_WINDOW_APPLIED);
        OK(vsl_blob_view_from_packet(packet,&view));
        vsl_live_packet_destroy(packet);
        OK(vsl_blob_view_bytes(view,&bytes));
        OK(vsl_blob_writer_append_window(writer,bytes,&status));
        CHECK(status == VSL_WINDOW_APPLIED);
        OK(vsl_blob_writer_append_window(writer,bytes,&status));
        CHECK(status == VSL_WINDOW_DUPLICATE);
        vsl_blob_view_destroy(view);
    }
    OK(vsl_blob_writer_finish(writer,&reader));
    vsl_blob_writer_destroy(writer);
    expect_data(reader);
    vsl_blob_reader_destroy(reader);
#ifdef VSL_BLOB_C_HAS_STORE
    VslBlobStore* store;
    VslBlobRef token;
    VslLivePacket* frame;
    VslLiveBytes data;
    OK(vsl_blob_store_open(STR("resume"),NULL,&store));
    OK(vsl_blob_store_stage(store,&writer));
    OK(vsl_blob_writer_bind_window(writer,record.reference));
    OK(vsl_timeline_read_chunk(timeline,record.reference,0,2,&status,&frame));
    OK(vsl_live_packet_bytes(frame,&data));
    OK(vsl_blob_writer_append_window(writer,data,&status));
    CHECK(status == VSL_WINDOW_APPLIED);
    OK(vsl_blob_writer_checkpoint(writer,&token));
    vsl_blob_writer_destroy(writer);
    OK(vsl_blob_store_resume(store,token,&writer));
    OK(vsl_blob_writer_bind_window(writer,record.reference));
    OK(vsl_blob_writer_append_window(writer,data,&status));
    CHECK(status == VSL_WINDOW_STALE);
    vsl_live_packet_destroy(frame);
    OK(vsl_timeline_read_chunk(timeline,record.reference,2,2,&status,&frame));
    OK(vsl_live_packet_bytes(frame,&data));
    OK(vsl_blob_writer_append_window(writer,data,&status));
    CHECK(status == VSL_WINDOW_APPLIED);
    vsl_live_packet_destroy(frame);
    OK(vsl_blob_writer_finish(writer,&reader));
    vsl_blob_writer_destroy(writer);
    vsl_blob_store_destroy(store);
    expect_data(reader);
    vsl_blob_reader_destroy(reader);
#endif
    OK(vsl_blob_reader_from_bytes(BYTES("other"),&reader));
    OK(vsl_blob_timeline_revise(timeline,2,reader,2));
    vsl_blob_reader_destroy(reader);
    {
        VslBlobReadRange req[2] = {{0,1,0},{2,2,0}};
        VslBlobView* views[2] = {NULL,NULL};
        size_t reads = 0;
        uint64_t read_bytes = 0;
        VslLiveBytes vb;
        OK(vsl_blob_reader_prefetch(snapshot,req,2,64,2,views,&reads,&read_bytes));
        CHECK(reads == 1 && read_bytes == 4);
        OK(vsl_blob_view_bytes(views[0],&vb));
        CHECK(vb.size == 1 && vb.data[0] == 'a');
        vsl_blob_view_destroy(views[0]);
        vsl_blob_view_destroy(views[1]);
    }
    {
        VslWindowRecord revised;
        VslLivePacket* manifest = NULL;
        VslLiveBytes mbytes;
        VslBlobReader* synced = NULL;
        VslWindowTextRef base_tref = record.reference;
        uint8_t out_buf[5];
        OK(vsl_timeline_find(timeline,2,&revised));
        OK(vsl_blob_timeline_block_manifest(timeline,revised.reference,0,&manifest));
        OK(vsl_live_packet_bytes(manifest,&mbytes));
        OK(vsl_blob_sync_blocks(base_tref,snapshot,revised.reference,mbytes,64,fetch_from_timeline,timeline,&synced));
        OK(vsl_blob_reader_read_at(synced,0,out_buf,5));
        CHECK(memcmp(out_buf,"other",5) == 0);
        vsl_blob_reader_destroy(synced);
        vsl_live_packet_destroy(manifest);
    }
    vsl_timeline_destroy(timeline);
    expect_data(snapshot);
#ifdef VSL_BLOB_C_HAS_CACHE
    VslWindowCacheOptions options;
    VslWindowCache* cache;
    uint32_t stored;
    OK(vsl_window_cache_options_init(&options,sizeof(options)));
    options.path = STR("cache.sqlite");
    options.host = STR("host");
    options.user = STR("user");
    options.subscription = STR("sub");
    OK(vsl_window_cache_open(&options,identity,&cache));
    OK(vsl_blob_cache_store(cache,2,1,snapshot,&stored));
    CHECK(stored);
    CHECK(vsl_blob_reader_from_cache(cache,2,2,&reader) == VSL_LIVE_NOT_FOUND && !reader);
    OK(vsl_blob_reader_from_cache(cache,2,1,&reader));
    OK(vsl_window_cache_clear(cache));
    vsl_window_cache_destroy(cache);
    expect_data(reader);
    vsl_blob_reader_destroy(reader);
#endif
    vsl_blob_reader_destroy(snapshot);
}
#endif

int main(void) {
    memory_test();
    live_test();
#ifdef VSL_BLOB_C_HAS_STORE
    store_test();
#endif
#ifdef VSL_BLOB_C_HAS_WINDOW
    window_test();
#endif
    return 0;
}
