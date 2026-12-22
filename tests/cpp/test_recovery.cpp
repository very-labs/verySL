#include "vsl/live/checkpoint.hpp"
#include "vsl/text/parser.hpp"
#include <stdexcept>
using namespace vsl;
using namespace vsl::compose;
using namespace vsl::live;
void check(bool ok) { if (!ok) throw std::runtime_error("recovery invariant failed"); }
template<class Error, class F> void expect_error(F action) {
    try { action(); } catch (const Error&) { return; }
    check(false);
}
void append_text() {
    auto m = text::parse_text("Item : Row { text = \"\u4E2D\", value = 0 }");
    auto schema = std::make_shared<Schema>(wire::FrozenModel(m.model).view());
    Splice init{"q",0,0,{{1,"Item"}}};
    EditLayer layer(schema), reference(schema);
    layer.apply({init});
    check(layer.view().text_size(1,"text")==3 && layer.view().read_text(1,"text",0)=="\u4E2D");
    std::string expected = "\u4E2D";
    for (size_t end : {4095,4096,4097,8192,16385,49039,49152,65535,65536,70001,262145}) {
        std::string suffix(end-expected.size(),'\0');
        for (size_t i=0; i<suffix.size(); ++i) suffix[i]=char((i+end)%251);
        auto prior = layer;
        layer.apply({AppendText{1,"text",expected.size(),suffix}});
        check(prior.view().read_text(1,"text",0)==expected);
        expected += suffix;
        reference = EditLayer(schema);
        reference.apply({init,SetField{1,"text",expected}});
        check(layer.hash()==reference.hash() && layer.snapshot()==reference.snapshot());
        for (size_t i=0; i<end; i+=997) check(layer.view().read_text(1,"text",i,5021)==expected.substr(i,5021));
        check(layer.view().read_text(1,"text",end).empty());
        expect_error<std::out_of_range>([&] { layer.view().read_text(1,"text",end+1); });
        expect_error<std::invalid_argument>([&] { layer.apply({AppendText{1,"text",end,"abc"}},layer.hash()); });
        check(layer.hash()==reference.hash() && layer.view().read_text(1,"text",0)==expected);
    }
    for (auto mode : {Encoding::Named,Encoding::Adaptive}) {
        Publisher pub(schema,1,1,4096,mode);
        Replica sub(schema,1);
        pub.publish({init},1);
        check(sub.receive(pub.checkpoint()) == Delivery::Applied);
        auto base = pub.head();
        auto held = pub.begin_checkpoint();
        for (auto offset : {u64(1),u64(4),u64(UINT64_MAX)})
            expect_error<std::invalid_argument>([&] { pub.publish({AppendText{1,"text",offset,"a"}},2); });
        expect_error<std::invalid_argument>([&] { pub.publish({AppendText{1,"value",0,"x"}},2); });
        expect_error<std::invalid_argument>([&] { pub.publish({AppendText{1,"text",3,""}},2); });
        expect_error<std::invalid_argument>([&] { pub.publish({AppendText{1,"text",3,"a"},AppendText{1,"text",3,"b"}},2); });
        check(pub.head() == base && std::get<std::string>(pub.view().get(1,"text")) == "\u4E2D");
        ChangeSet ops{AppendText{1,"text",3,std::string("\0x",2)},AppendText{1,"text",5,"\u6587"}};
        auto delta = pub.publish(ops,2);
        auto frame = decode_frame(delta);
        check(delta[3]==3 && frame.changes == ops);
        frame.snapshot = true;
        expect_error<std::invalid_argument>([&] { encode_frame(frame); });
        frame.snapshot = false;
        std::get<AppendText>(frame.changes[0]).offset = 2;
        check(sub.receive_ex(encode_frame(frame)).reason == SyncReason::InvalidFrame && sub.ack()==base);
        std::get<AppendText>(frame.changes[0]).offset = UINT64_MAX;
        expect_error<std::invalid_argument>([&] { encode_frame(frame); });
        auto mixed = pub.publish({SetField{1,"text",std::string("a")},AppendText{1,"text",1,"b"},
                                  ResetField{1,"text"},AppendText{1,"text",3,"!"}},3);
        check(sub.receive_ex(mixed).reason == SyncReason::MissingRevision);
        auto batch = pub.resume(base,{4096,2});
        check(batch.packets.size()==2 && *batch.packets[0]==delta);
        check(sub.receive(delta)==Delivery::Applied && sub.receive(delta)==Delivery::Duplicate);
        check(std::get<std::string>(sub.view().get(1,"text")) == std::string("\u4E2D\0x\u6587",8));
        check(sub.receive(mixed)==Delivery::Applied && sub.ack()==pub.head());
        check(std::get<std::string>(sub.view().get(1,"text")) == "\u4E2D!");
        Replica old(schema,1);
        CheckpointReader reader(old);
        while (!held.done()) check(reader.append(held.next(100)).delivery == Delivery::Applied);
        check(reader.finish(old).current==base);
        auto snapshot = pub.checkpoint();
        check(snapshot[3]==1 && old.receive(snapshot)==Delivery::Applied && old.ack()==pub.head());
        auto long_text = std::string(150000,'a');
        pub.publish({SetField{1,"text",long_text}},4);
        auto prior = pub.head();
        auto tail = pub.publish({AppendText{1,"text",long_text.size(),"ok"}},5);
        check(tail.size()<64 && pub.retained_bytes()==tail.size() && pub.resume(prior).front()==tail);
        CheckpointReader load(old);
        auto writer = pub.begin_checkpoint();
        while (!writer.done()) check(load.append(writer.next(4096)).delivery==Delivery::Applied);
        check(load.finish(old).current==pub.head() && std::get<std::string>(old.view().get(1,"text"))==long_text+"ok");
    }
    Publisher exact(schema,1,1,4096,Encoding::Named,{96+33+20+36+4,3});
    exact.publish({init,AppendText{1,"text",3,"a"}},1);
    auto before = exact.head();
    expect_error<std::length_error>([&] { exact.publish({AppendText{1,"text",4,"b"}},2); });
    check(exact.head()==before);
}
void count_boundaries(SharedSchema schema) {
    expect_error<std::invalid_argument>([&] { Publisher p(schema,1,1,0,Encoding::Named,{95,0}); });
    Publisher empty(schema,1,1,0,Encoding::Named,{96,0});
    Replica dest(schema,1);
    CheckpointReader zero(dest,{96,0});
    check(zero.append(empty.begin_checkpoint().next(SIZE_MAX)).delivery == Delivery::Applied);
    check(zero.finish(dest).delivery == Delivery::Applied);
    Splice one{"q",0,0,{{UINT64_MAX,"Item"}}};
    expect_error<std::length_error>([&] { empty.publish({one},1); });
    constexpr size_t exact = 96 + 32 + 1 + 16 + 4;
    Publisher small(schema,1,2,0,Encoding::Named,{exact,2});
    small.publish({one},UINT64_MAX);
    expect_error<std::invalid_argument>([&] { small.publish({one},0); });
    CheckpointReader short_by_one(dest,{exact-1,2}), enough(dest,{exact,2});
    auto part = small.begin_checkpoint().next(SIZE_MAX);
    check(short_by_one.append(part).reason == SyncReason::BudgetExceeded && short_by_one.position()==0);
    check(enough.append(part).delivery == Delivery::Applied && enough.finish(dest).current == small.head());

    Publisher pub(schema,1,3,SIZE_MAX);
    Splice add{"q",0,0,{}};
    for (u32 i=1; i<max_frame_items; ++i) add.insert.push_back({i,"Item"});
    Frame frame;
    frame.changes.emplace_back(std::move(add));
    auto& items = std::get<Splice>(frame.changes.front()).insert;
    items.push_back({max_frame_items,"Item"});
    expect_error<std::invalid_argument>([&] { encode_frame(frame); });
    items.pop_back();
    auto start = pub.head();
    auto packet = pub.publish(std::move(frame.changes),1);
    check(decode_frame(packet).changes.size() == 1);
    auto full = pub.head();
    auto stopped = pub.resume(start,{SIZE_MAX,0});
    check(stopped.reason == SyncReason::BudgetExceeded && stopped.next == start && stopped.packets.empty());
    check(pub.resume(start,{packet.size(),1}).next == full);
    expect_error<std::length_error>([&] { pub.publish({SetField{1,"value",i64(1)}},2); });
    expect_error<std::out_of_range>([&] { pub.publish({Splice{"q",UINT32_MAX,1,{}}},2); });
    check(pub.head() == full && pub.retained_bytes() == packet.size());
    CheckpointReader load(dest), limited(dest,{max_frame_bytes,max_frame_items-1});
    auto writer = pub.begin_checkpoint();
    while (!writer.done()) {
        auto block = writer.next(49152);
        check(load.append(block).delivery == Delivery::Applied);
        check(limited.append(block).reason == (writer.done() ? SyncReason::BudgetExceeded : SyncReason::None));
    }
    check(dest.ack() == small.head() && load.finish(dest).current == full);
    pub.publish({Splice{"q",0,1,{}},SetField{2,"value",i64(1)}},2);
    check(pub.head().revision == 2);
}
void pinned_pages() {
    auto model = text::parse_text("Item : Row { value = 0 }");
    auto schema = std::make_shared<Schema>(wire::FrozenModel(model.model).view());
    Publisher pub(schema,1,1,0);
    Splice seed{"q",0,0,{}};
    for (u64 i=1; i<=9000; ++i) seed.insert.push_back({2*i,"Item"});
    ChangeSet initial{seed};
    for (i64 i=1; i<=9000; ++i) initial.emplace_back(SetField{u64(2*i),"value",i});
    pub.publish(initial,1);
    auto frozen = pub.head();
    auto writer = pub.begin_checkpoint();
    ChangeSet changes;
    for (u32 i=0; i<100; ++i) {
        changes.emplace_back(Move{2*u64(i+1),"list"+std::to_string(i),0});
        changes.emplace_back(Splice{"q",255,0,{{2*u64(i)+1,"Item"}}});
    }
    changes.emplace_back(Splice{"q",200,8500,{}});
    changes.emplace_back(SetField{18000,"value",i64(-1)});
    auto delta = pub.publish(changes,2);
    Replica sub(schema,1);
    CheckpointReader reader(sub);
    while (!writer.done()) check(reader.append(writer.next(4096)).delivery==Delivery::Applied);
    check(reader.finish(sub).current==frozen && sub.view().ids("q").size()==9000);
    for (i64 i=1; i<=9000; ++i) check(std::get<i64>(sub.view().get(2*i,"value"))==i);
    check(sub.receive(delta)==Delivery::Applied && sub.ack()==pub.head());
    check(sub.view().ids("q").size()==500 && sub.view().ids("list99")==std::vector<u64>{200});
    Replica restored(schema,1);
    check(restored.receive(pub.checkpoint())==Delivery::Applied && restored.ack()==pub.head());
    check(restored.view().ids("q")==sub.view().ids("q"));
    EditLayer layer(schema);
    layer.apply(initial);
    auto copy = layer;
    expect_error<std::invalid_argument>([&] { layer.apply(changes,frozen.hash); });
    check(layer.snapshot()==copy.snapshot());
    layer.apply(changes,pub.head().hash);
    check(copy.hash()==frozen.hash && copy.ids("q").size()==9000);
}
int main() {
    pinned_pages();
    auto parsed = text::parse_text("Item : Row { text = \"\", value = 0 }");
    auto schema = std::make_shared<Schema>(wire::FrozenModel(parsed.model).view());
    count_boundaries(schema);
    append_text();
    Publisher pub(schema,7,1,4096), fork(schema,7,1,4096);
    Splice initial{"items",0,0,{{1,"Item"}}};
    pub.publish({initial},1);
    fork.publish({initial,SetField{1,"value",i64(2)}},1);
    Replica sub(schema,7);
    check(sub.receive(fork.checkpoint()) == Delivery::Applied);
    auto divergent = sub.ack();
    check(sub.receive(pub.resume(divergent).front()) == Delivery::Resync);
    check(sub.receive(pub.checkpoint()) == Delivery::Resync && sub.ack() == divergent);
    check(sub.receive_ex(pub.checkpoint()).reason == SyncReason::Diverged);
    check(sub.receive_ex(pub.checkpoint(),schema->hash()+1).reason == SyncReason::SchemaMismatch);
    auto corrupt = pub.checkpoint();
    corrupt.back() ^= 1;
    check(sub.reset_from_checkpoint(corrupt,divergent).reason == SyncReason::ChecksumMismatch);
    check(sub.reset_from_checkpoint(pub.checkpoint(),divergent).delivery == Delivery::Applied);
    check(sub.ack() == pub.head());
    check(sub.reset_from_checkpoint(fork.checkpoint(),divergent).reason == SyncReason::StateChanged);
    auto start = pub.head();
    auto first = pub.publish({SetField{1,"value",i64(5)}},2);
    auto last = pub.publish({SetField{1,"value",i64(6)}},3);
    check(sub.receive_ex(last).reason == SyncReason::MissingRevision);
    check(sub.reset_from_checkpoint(first,start).reason == SyncReason::InvalidFrame);
    auto tiny = pub.resume(start,{first.size()-1,2});
    check(tiny.reason == SyncReason::BudgetExceeded && tiny.required_bytes == first.size() && tiny.next == start);
    auto batch = pub.resume(start,{4096,1});
    check(batch.has_more && batch.bytes == first.size() && batch.packets.size() == 1);
    check(batch.packets[0] == pub.resume(start,{first.size(),2}).packets[0]);
    check(sub.receive(*batch.packets[0]) == Delivery::Applied && sub.ack() == batch.next);
    auto rest = pub.resume(batch.next,{4096,2});
    check(!rest.has_more && rest.next == pub.head() && *rest.packets[0] == last);
    pub.publish({SetField{1,"text",std::string(8192,'a')}},4);
    check(pub.resume(start,{4096,2}).reason == SyncReason::HistoryExpired && *batch.packets[0] == first);
    auto view = pub.view();
    auto writer = pub.begin_checkpoint();
    CheckpointReader reader(sub);
    auto frozen = writer.target();
    size_t estimate = writer.estimated_bytes(4096);
    check(pub.checkpoint_upper_bound(4096) >= estimate);
    auto chunk = writer.next(4096);
    auto paused = writer;
    check(reader.append(writer.next(4096)).reason == SyncReason::MissingChunk);
    check(reader.append(chunk).delivery == Delivery::Applied);
    check(reader.append(chunk).delivery == Delivery::Duplicate);
    auto changed = pub.begin_checkpoint();
    check(reader.append(changed.next(90)).reason == SyncReason::ChunkConflict);
    check(reader.append(changed.next(100)).reason == SyncReason::ChunkConflict);
    check(reader.position() == 1);
    bool rejected = false;
    try { paused.next(CheckpointWriter::overhead); } catch (const std::invalid_argument&) { rejected = true; }
    check(rejected && paused.position() == 1);
    check(reader.finish(sub).reason == SyncReason::CheckpointRequired);
    check(sub.ack() == batch.next);
    pub.publish({Move{1,"ready",0},SetField{1,"value",i64(99)}},5);
    check(view.hash() == pub.head().hash && view.ids("ready").size() == 1);
    auto other = pub.begin_checkpoint();
    check(reader.append(other.next(4096)).reason == SyncReason::Diverged);
    size_t sent = chunk.size();
    while (!paused.done()) {
        auto part = paused.next(4096);
        sent += part.size();
        check(part.size() <= 4096);
        auto damaged = part;
        damaged.back() ^= 1;
        check(reader.append(damaged).reason == SyncReason::ChecksumMismatch);
        check(reader.append(part).delivery == Delivery::Applied);
        check(sub.ack() == batch.next && sub.view().hash() == batch.next.hash);
    }
    check(sent == estimate && reader.complete());
    check(reader.append(chunk).delivery == Delivery::Stale);
    check(reader.finish(sub).delivery == Delivery::Applied && sub.ack() == frozen);
    check(std::get<std::string>(sub.view().get(1,"text")) == std::string(8192,'a'));
    CheckpointReader late(sub);
    auto old = pub.begin_checkpoint();
    while (!old.done()) check(late.append(old.next(1024)).delivery == Delivery::Applied);
    for (auto& p : pub.resume(sub.ack(),{4096,10}).packets) check(sub.receive(*p) == Delivery::Applied);
    check(late.finish(sub,true).reason == SyncReason::StateChanged && sub.ack() == pub.head());
    Replica split(schema,7);
    check(split.receive(fork.checkpoint()) == Delivery::Applied);
    Publisher original(schema,7,1,0);
    original.publish({initial},1);
    CheckpointReader reset(split);
    auto stream = original.begin_checkpoint();
    while (!stream.done()) check(reset.append(stream.next(128)).delivery == Delivery::Applied);
    check(reset.finish(split).reason == SyncReason::Diverged);
    check(reset.finish(split,true).delivery == Delivery::Applied && split.ack() == original.head());
    Publisher empty(schema,7,2,0);
    CheckpointReader clear(split);
    auto zero = empty.begin_checkpoint();
    check(empty.checkpoint_upper_bound(86) >= zero.estimated_bytes(86));
    while (!zero.done()) check(clear.append(zero.next(CheckpointWriter::overhead+1)).delivery == Delivery::Applied);
    check(clear.finish(split).delivery == Delivery::Applied && split.view().ids("items").empty());
    check(split.reset_from_checkpoint(original.checkpoint(),split.ack()).delivery == Delivery::Stale);
    Publisher messages(schema,7,3,200000);
    messages.publish({initial,Splice{"other",0,0,{{2,"Item"}}}},1);
    auto before = messages.head();
    auto big = messages.publish({SetField{2,"text",std::string(150000,'x')}},2);
    check(messages.resume(before,{65535,1}).required_bytes == big.size());
    CheckpointReader fallback(split);
    auto multi = messages.begin_checkpoint();
    check(messages.checkpoint_upper_bound(16384) >= multi.estimated_bytes(16384));
    while (!multi.done()) check(fallback.append(multi.next(16384)).delivery == Delivery::Applied);
    check(fallback.finish(split).delivery == Delivery::Applied && split.ack() == messages.head());
    check(split.view().get(2,"text") == messages.view().get(2,"text"));
    auto wrong = text::parse_text("Item : Row { text = \"other\", value = 0 }");
    Replica incompatible(wire::FrozenModel(wrong.model).view(),7);
    CheckpointReader mismatch(incompatible);
    check(mismatch.append(messages.begin_checkpoint().next(4096)).reason == SyncReason::SchemaMismatch);
    {
        std::string key(128,'a');
        auto model = text::parse_text("Item : Row { "+key+" = \"\" }");
        auto desc = std::make_shared<Schema>(wire::FrozenModel(model.model).view());
        CheckpointLimits limits{max_frame_bytes*2,100};
        Publisher edge(desc,8,1,4096,Encoding::Adaptive,limits);
        edge.publish({initial},1);
        edge.publish({SetField{1,key,std::string(max_frame_bytes-64,'z')}},2);
        edge.publish({AppendText{1,key,max_frame_bytes-64,std::string(128,'y')}},3);
        check(edge.view().text_size(1,key)==max_frame_bytes+64);
        expect_error<std::length_error>([&] { edge.checkpoint(); });
        Replica dest(desc,8);
        CheckpointReader receive(dest,limits);
        auto send = edge.begin_checkpoint();
        auto frozen = edge.head();
        auto bound = edge.checkpoint_upper_bound(49152);
        auto delta = edge.publish({AppendText{1,key,max_frame_bytes+64,"!"}},4);
        size_t sent = 0;
        while (!send.done()) {
            auto part = send.next(49152);
            sent += part.size();
            check(receive.append(part).delivery == Delivery::Applied);
        }
        check(sent<=bound && receive.finish(dest).delivery == Delivery::Applied && dest.ack() == frozen);
        check(dest.view().read_text(1,key,max_frame_bytes-65)=="z"+std::string(128,'y'));
        check(dest.receive(delta)==Delivery::Applied && dest.ack()==edge.head());
        check(dest.view().read_text(1,key,max_frame_bytes+63)=="y!");
    }
    Publisher large(schema,9,1,0,Encoding::Adaptive,{64*1024*1024,1100000});
    for (u32 i = 0; i < 10; ++i) {
        Splice add{"queue",i*100000,0,{}};
        for (u32 j=1;j<=100000;++j) add.insert.push_back({add.start+j,"Item"});
        ChangeSet changes;
        changes.emplace_back(std::move(add));
        large.publish(std::move(changes),i+1);
    }
    Replica client(schema,9);
    bool oversized = false;
    try { large.checkpoint(); } catch (const std::length_error&) { oversized = true; }
    check(oversized);
    CheckpointReader load(client,{64*1024*1024,1100000});
    CheckpointReader limited(client,{4096,10});
    auto million = large.begin_checkpoint();
    size_t n = 0, total = 0;
    while (!million.done()) {
        auto part = million.next(48*1024);
        total += part.size();
        if (!n++) check(limited.append(part).reason == SyncReason::BudgetExceeded);
        check(part.size() <= 48*1024 && load.append(part).delivery == Delivery::Applied);
    }
    check(total <= large.checkpoint_upper_bound(48*1024));
    check(load.finish(client).delivery == Delivery::Applied && client.ack() == large.head());
    check(client.view().ids("queue") == large.view().ids("queue"));
}
