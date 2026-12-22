#include "vsl/vsl_c.h"
#include "vsl/vsl_live_c.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s (%s)\n",__LINE__,#x,vsl_live_last_error()); exit(1); } } while (0)
#define OK(x) CHECK((x) == VSL_LIVE_OK)
#define STR(s) ((VslLiveString){(s),sizeof(s)-1})

static VslLiveBytes borrowed(const VslLivePacket* p) {
    VslLiveBytes bytes;
    OK(vsl_live_packet_bytes(p,&bytes));
    return bytes;
}

static VslLiveSchema* make_schema(uint64_t* hash) {
    const char source[] = "Task : Row { priority = 0, content = \"\", weight = 0.5 }";
    VslModel* m = vsl_model_parse_text(source,sizeof(source)-1,NULL);
    CHECK(m);
    VslOwnedBuf encoded = vsl_model_encode_vslb(m,0);
    VslView* v = vsl_view_open(encoded.data,encoded.len,VSL_VIEW_FLAG_VERIFY,NULL);
    CHECK(v);
    VslLiveSchema *schemas[3], *owned;
    OK(vsl_live_schema_from_model(m,&schemas[0]));
    OK(vsl_live_schema_from_vslb((VslLiveBytes){encoded.data,encoded.len},&schemas[1]));
    OK(vsl_live_schema_from_view(v,&schemas[2]));
    vsl_view_close(v);
    vsl_free_buf(encoded);
    vsl_model_destroy(m);
    OK(vsl_live_schema_retain(schemas[2],&owned));
    uint64_t base, count;
    OK(vsl_live_schema_hash(owned,hash,&base));
    VslLiveField f;
    OK(vsl_live_schema_field(owned,STR("Task"),STR("content"),&f));
    for (int i=0;i<3;++i) {
        uint64_t h,b;
        VslLiveString name;
        VslLiveField first;
        OK(vsl_live_schema_hash(schemas[i],&h,&b));
        CHECK(h==*hash && b==base);
        OK(vsl_live_schema_type_count(schemas[i],&count));
        CHECK(count==1);
        OK(vsl_live_schema_type_at(schemas[i],0,&name,&count));
        CHECK(count==3 && name.size==4 && !memcmp(name.data,"Task",4));
        OK(vsl_live_schema_field_at(schemas[i],name,0,&first));
        CHECK(first.id==f.id && first.kind==VSL_LIVE_STRING);
        vsl_live_schema_destroy(schemas[i]);
    }
    CHECK(vsl_live_schema_field(owned,STR("Task"),STR("bad"),&f)==VSL_LIVE_NOT_FOUND);
    return owned;
}

static void segmented(VslLiveWriter* w,VslLiveReplica* r) {
    VslLiveReader* reader;
    VslLiveReceiveResult res;
    VslLiveAck target, before;
    uint64_t estimate, sent=0, pos=0, received=0;
    uint32_t done=0, complete=0;
    OK(vsl_live_replica_ack(r,&before));
    OK(vsl_live_reader_create(r,NULL,&reader));
    OK(vsl_live_writer_estimate(w,4096,&estimate));
    OK(vsl_live_reader_finish(reader,r,0,&res));
    CHECK(res.reason==VSL_LIVE_CHECKPOINT_REQUIRED);
    while (!done) {
        VslLivePacket* page;
        OK(vsl_live_writer_next(w,4096,&page));
        VslLiveBytes b=borrowed(page);
        CHECK(b.size<=4096);
        sent+=b.size;
        OK(vsl_live_reader_append(reader,b,&res));
        CHECK(res.delivery==VSL_LIVE_APPLIED && res.current.hash==before.hash);
        OK(vsl_live_reader_append(reader,b,&res));
        CHECK(res.delivery==VSL_LIVE_DUPLICATE);
        vsl_live_packet_destroy(page);
        OK(vsl_live_writer_state(w,&target,&pos,&done));
        OK(vsl_live_reader_state(reader,&received,&complete));
        CHECK(pos==received && complete==done);
    }
    CHECK(sent==estimate && pos>1);
    OK(vsl_live_reader_finish(reader,r,0,&res));
    CHECK(res.delivery==VSL_LIVE_APPLIED && res.current.hash==target.hash);
    vsl_live_reader_destroy(reader);
    vsl_live_writer_destroy(w);
}

int main(void) {
    CHECK(vsl_live_abi_version()==VSL_LIVE_ABI_VERSION);
    VslLiveOptions o;
    OK(vsl_live_options_init(&o,sizeof o));
    uint64_t hash;
    VslLiveSchema* schema=make_schema(&hash);
    VslLivePublisher* p;
    VslLiveReplica *r,*late;
    o.version++;
    CHECK(vsl_live_publisher_create(schema,1,1,&o,&p)==VSL_LIVE_UNSUPPORTED_VERSION && !p);
    CHECK(*vsl_live_last_error());
    o.version=VSL_LIVE_ABI_VERSION;
    o.encoding=VSL_LIVE_ADAPTIVE;
    OK(vsl_live_publisher_create(schema,1,1,&o,&p));
    OK(vsl_live_replica_create(schema,1,&r));
    OK(vsl_live_replica_create(schema,1,&late));
    vsl_live_schema_destroy(schema);

    VslLiveChanges* changes;
    VslLivePacket *delta,*full,*shared;
    VslLiveReceiveResult res;
    VslLiveInstance rows[]={{1,STR("Task")},{2,STR("Task")}};
    OK(vsl_live_changes_create(&changes));
    OK(vsl_live_changes_splice(changes,STR("queue"),0,0,rows,2));
    OK(vsl_live_changes_set(changes,1,STR("priority"),(VslLiveScalar){.kind=VSL_LIVE_INT,.integer=5}));
    OK(vsl_live_publisher_publish(p,changes,10,&delta));
    OK(vsl_live_replica_receive(r,borrowed(delta),&hash,&res));
    CHECK(res.reason==VSL_LIVE_EPOCH_MISMATCH);
    vsl_live_packet_destroy(delta);
    OK(vsl_live_publisher_checkpoint(p,&full));
    OK(vsl_live_packet_retain(full,&shared));
    CHECK(borrowed(full).data==borrowed(shared).data);
    vsl_live_packet_destroy(full);
    uint64_t wrong=hash+1;
    OK(vsl_live_replica_receive(r,borrowed(shared),&wrong,&res));
    CHECK(res.reason==VSL_LIVE_SCHEMA_MISMATCH);
    OK(vsl_live_replica_reset(r,borrowed(shared),res.current,&hash,&res));
    CHECK(res.delivery==VSL_LIVE_APPLIED);
    VslLiveAck baseline=res.current,head;
    OK(vsl_live_replica_reset(r,borrowed(shared),(VslLiveAck){0},NULL,&res));
    CHECK(res.reason==VSL_LIVE_STATE_CHANGED);
    vsl_live_packet_destroy(shared);

    OK(vsl_live_changes_clear(changes));
    OK(vsl_live_changes_reset(changes,1,STR("priority")));
    OK(vsl_live_changes_move(changes,99,STR("done"),0));
    CHECK(vsl_live_publisher_publish(p,changes,11,&delta)!=VSL_LIVE_OK && !delta);
    OK(vsl_live_publisher_head(p,&head));
    CHECK(head.hash==baseline.hash && head.revision==baseline.revision);
    OK(vsl_live_changes_clear(changes));
    OK(vsl_live_changes_move(changes,2,STR("done"),0));
    OK(vsl_live_changes_set(changes,1,STR("weight"),(VslLiveScalar){.kind=VSL_LIVE_FLOAT,.real=3.5}));
    OK(vsl_live_publisher_publish(p,changes,11,&delta));
    vsl_live_packet_destroy(delta);
    OK(vsl_live_changes_clear(changes));
    static char text[131072];
    memset(text,'x',sizeof text);
    text[65536]=0;
    OK(vsl_live_changes_append(changes,1,STR("content"),0,(VslLiveString){text,sizeof text}));
    text[65536]='y';
    OK(vsl_live_publisher_publish(p,changes,12,&delta));
    OK(vsl_live_replica_receive(r,borrowed(delta),NULL,&res));
    CHECK(res.reason==VSL_LIVE_MISSING_REVISION);
    vsl_live_packet_destroy(delta);
    vsl_live_changes_destroy(changes);
    uint64_t budget,retained;
    OK(vsl_live_publisher_history(p,&budget,&retained));
    CHECK(budget==o.history_bytes && retained>=sizeof text);
    VslLiveResumeBatch* batch;
    VslLiveResumeInfo info;
    OK(vsl_live_publisher_resume(p,baseline,1,2,&batch));
    OK(vsl_live_resume_info(batch,&info));
    CHECK(info.has_more && info.reason==VSL_LIVE_BUDGET_EXCEEDED && info.required_bytes>1 && info.count==0);
    vsl_live_resume_destroy(batch);
    for (int i=0;i<2;++i) {
        OK(vsl_live_publisher_resume(p,info.next,budget,1,&batch));
        OK(vsl_live_resume_info(batch,&info));
        CHECK(info.count==1 && info.has_more==(i==0));
        OK(vsl_live_resume_packet(batch,0,&delta));
        vsl_live_resume_destroy(batch);
        size_t needed;
        CHECK(vsl_live_packet_copy(delta,NULL,0,&needed)==VSL_LIVE_BUFFER_TOO_SMALL);
        uint8_t* buf=malloc(needed);
        CHECK(buf && needed==info.bytes);
        OK(vsl_live_packet_copy(delta,buf,needed,&needed));
        vsl_live_packet_destroy(delta);
        OK(vsl_live_replica_receive(r,(VslLiveBytes){buf,needed},&hash,&res));
        free(buf);
        CHECK(res.delivery==VSL_LIVE_APPLIED && res.current.hash==info.next.hash);
    }
    VslLiveWriter* w;
    OK(vsl_live_writer_create(p,&w));
    vsl_live_publisher_destroy(p);
    segmented(w,late);
    VslLiveScalar value;
    OK(vsl_live_replica_get(late,1,STR("priority"),&value));
    CHECK(value.kind==VSL_LIVE_INT && value.integer==5);
    OK(vsl_live_replica_get(late,1,STR("weight"),&value));
    CHECK(value.kind==VSL_LIVE_FLOAT && value.real==3.5);
    uint64_t ids[2],length;
    size_t n;
    CHECK(vsl_live_replica_ids(late,STR("queue"),NULL,0,&n)==VSL_LIVE_BUFFER_TOO_SMALL && n==1);
    OK(vsl_live_replica_ids(late,STR("done"),ids,2,&n));
    CHECK(n==1 && ids[0]==2);
    OK(vsl_live_replica_text_size(r,1,STR("content"),&length));
    CHECK(length==sizeof text);
    char part[3];
    OK(vsl_live_replica_read_text(late,1,STR("content"),65535,part,sizeof part,&n));
    CHECK(n==3 && !memcmp(part,"x\0x",3));
    vsl_live_replica_destroy(r);
    vsl_live_replica_destroy(late);
    return 0;
}
