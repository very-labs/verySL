#include "vsl/live/sync.hpp"
#include "vsl/text/parser.hpp"
#include <algorithm>
#include <bit>
#include <random>
#include <fstream>
#include <filesystem>
#include <stdexcept>

using namespace vsl;
using namespace vsl::compose;
using namespace vsl::live;
void check(bool ok) { if (!ok) throw std::runtime_error("sync invariant failed"); }
template<class F> void rejects(F f) {
    try { f(); } catch (const std::exception&) { return; }
    throw std::runtime_error("expected rejection");
}
int main() {
    auto schema = text::parse_text("Task : Row { priority = 0, content = \"default\", weight = 1.25 }");
    check(!schema.diags.has_errors());
    auto base = wire::FrozenModel(schema.model).view();
    EditLayer layer(base);
    auto initial = Splice{"later", 0, 0, {{1, "Task"}, {2, "Task"}}};
    {
        auto desc = layer.schema();
        auto other = text::parse_text("Task : Row { weight = 1.25, priority = 0, content = \"default\" }");
        Schema reordered{wire::ModelView(other.model)};
        check(desc->hash() == reordered.hash());
        check(desc->type("Task").field("priority").id == reordered.type("Task").field("priority").id);
        auto newer = text::parse_text("Task : Row { added = 0, priority = 0 }");
        Schema changed{wire::ModelView(newer.model)};
        check(changed.hash() != desc->hash() && changed.type("Task").field("priority").id ==
              desc->type("Task").field("priority").id);
        Publisher source(desc,7,1,4096,Encoding::Adaptive);
        Replica receiver(desc,7);
        check(source.publish({initial},1)[3] == 1);
        check(receiver.receive(source.checkpoint()) == Delivery::Applied);
        auto baseline = receiver.ack();
        ChangeSet batch{SetField{1,"content",std::string("a\0b",3)},SetField{1,"priority",INT64_MIN},
                        SetField{1,"weight",-0.0},ResetField{2,"content"}};
        auto mask = source.publish(batch,2);
        check(mask[3] == 2 && mask.at(27) == 4);
        check(decode_frame(mask,reordered).changes == batch);
        rejects([&] { decode_frame(mask,changed); });
        rejects([&] { decode_frame(mask); });
        auto malformed = mask;
        malformed[30] |= 0x80;
        u64 sum = 14695981039346656037ULL ^ desc->hash();
        for (size_t i=0; i<malformed.size()-8; ++i) sum = (sum ^ malformed[i]) * 1099511628211ULL;
        for (size_t i=malformed.size()-8; i<malformed.size(); ++i, sum >>= 8) malformed[i] = u8(sum);
        rejects([&] { receiver.receive(malformed); });
        check(receiver.ack() == baseline);
        auto single = source.publish({SetField{2,"priority",i64(12)}},3);
        check(single[3] == 2 && single.at(27) == 0);
        check(receiver.receive(single) == Delivery::Resync);
        for (auto& packet : source.resume(baseline)) check(receiver.receive(packet) == Delivery::Applied);
        check(receiver.ack() == source.head());
        check(receiver.receive(single) == Delivery::Duplicate);
        check(source.checkpoint()[3] == 1);
        EditLayer original(desc);
        original.apply({initial,SetField{2,"priority",i64(3)}});
        auto clone = original;
        original.apply({Splice{"later",0,2,{}}});
        clone.apply({Move{2,"now",0},Move{1,"now",1}});
        check(clone.schema() == desc && std::get<i64>(clone.get(2,"priority")) == 3);
        clone.apply({Move{1,"later",0},ResetField{2,"priority"}});
        check(std::get<i64>(clone.get(2,"priority")) == 0);
    }
    auto view = layer.view();
    {
        std::string source = "Wide : Row { a = 0";
        for (int i = 0; i < 1023; ++i) source += ", field" + std::to_string(i) + " = 0";
        auto wide = text::parse_text(source + " }");
        check(!wide.diags.has_errors());
        Schema dict{wire::ModelView(wide.model)};
        check(dict.field_count() == 1024);
        Frame update;
        update.changes = {SetField{5,"a",i64(1)},SetField{5,std::string(dict.name(1023)),i64(2)}};
        auto sparse = encode_frame(update,dict);
        check(sparse.at(27) == 0 && decode_frame(sparse,dict).changes == update.changes);
        update.changes.clear();
        for (u32 i = 0; i < 1024; ++i) update.changes.emplace_back(SetField{5,std::string(dict.name(i)),i64(i)});
        auto dense = encode_frame(update,dict);
        check(dense.at(28) == 4 && decode_frame(dense,dict).changes == update.changes);
        check(dense.size() < encode_frame(update).size());
    }
    layer.apply({initial, SetField{1,"content",std::string("hello")}});
    check(std::get<std::string>(view.get(2,"content")) == "default");
    check(std::get<std::string>(view.get(1,"content")) == "hello");
    const auto old = layer.hash();
    rejects([&] { layer.apply({Move{1,"now",0}, SetField{2,"content",i64(3)}}); });
    rejects([&] { layer.apply({Move{1,"later",2}}); });
    rejects([&] { layer.apply({Splice{"later",0,0,{{2,"Task"}}}}); });
    rejects([&] { layer.apply({Splice{"later",0,UINT32_MAX,{}}}); });
    rejects([&] { layer.apply({ResetField{1,"content"}},old); });
    check(view.hash() == old && view.ids("later") == std::vector<u64>{1,2});
    layer.apply({Move{2,"later",0}, Move{1,"now",0}, ResetField{1,"content"}});
    check(std::get<std::string>(view.get(1,"content")) == "default");
    EditLayer copy{wire::ModelView(schema.model)};
    copy.apply(layer.snapshot(), layer.hash());
    check(copy.snapshot() == layer.snapshot());
    {
        auto frozen = wire::FrozenModel(schema.model);
        auto data = frozen.bytes();
        const auto path = "sync-prototype-test.vslb";
        std::ofstream(path,std::ios::binary).write(reinterpret_cast<const char*>(data.data()),data.size());
        {
            EditLayer mapped(wire::MappedModel(path).view());
            mapped.apply(copy.snapshot(),copy.hash());
            check(mapped.get(1,"content") == copy.get(1,"content"));
        }
        std::filesystem::remove(path);
    }

    Frame frame{UINT64_MAX,1,0,1,9,7,8,false,{initial, SetField{2,"content",std::string("a\0b",3)},
        SetField{1,"priority",INT64_MIN}, SetField{1,"priority",INT64_MAX}, SetField{2,"weight",-0.0},
        Move{2,"now",0}, ResetField{1,"content"}}};
    auto bytes = encode_frame(frame);
    check(encode_frame(decode_frame(bytes)) == bytes);
    for (size_t i = 0; i < bytes.size(); ++i) {
        rejects([&] { decode_frame(std::span(bytes).first(i)); });
        bytes[i] ^= 1;
        rejects([&] { decode_frame(bytes); });
        bytes[i] ^= 1;
    }
    Publisher pub(base,7,1,4096);
    Replica sub(base,7);
    auto first = pub.publish({initial},5);
    check(sub.receive(first) == Delivery::Resync);
    check(sub.receive(pub.checkpoint()) == Delivery::Applied);
    auto at1 = sub.ack();
    auto edit = pub.publish({SetField{1,"priority",i64(4)},SetField{1,"priority",i64(8)}},9);
    check(decode_frame(edit).changes.size() == 1);
    auto moved = pub.publish({Move{1,"now",0}},10);
    check(sub.receive(moved) == Delivery::Resync && sub.ack() == at1);
    auto bad = decode_frame(edit);
    bad.target_hash ^= 1;
    rejects([&] { sub.receive(encode_frame(bad)); });
    check(sub.ack() == at1 && sub.view().hash() == at1.hash);
    auto replay = pub.resume(at1);
    check(replay.size() == 2);
    for (auto& packet : replay) check(sub.receive(packet) == Delivery::Applied);
    check(sub.receive(moved) == Delivery::Duplicate && sub.receive(edit) == Delivery::Stale);
    check(pub.resume(sub.ack()).empty() && sub.ack() == pub.head());
    rejects([&] { pub.publish({Move{2,"now",0}},10); });
    rejects([&] { pub.publish({Move{2,"now",0},Move{3,"now",0}},11); });
    check(pub.head() == sub.ack() && pub.view().ids("later") == std::vector<u64>{2});
    check(std::get<i64>(sub.view().get(2,"priority")) == 0);
    sub.receive(pub.publish({Splice{"later",0,1,{}}},11));
    Publisher restart(base,7,2,128);
    check(sub.receive(restart.publish({initial},1)) == Delivery::Resync);
    check(sub.receive(restart.checkpoint()) == Delivery::Applied);
    check(sub.receive(moved) == Delivery::Stale);
    auto before = sub.ack();
    std::mt19937 rng(37);
    std::vector<u64> reference{1,2};
    for (u64 i = 2; i < 502; ++i) {
        auto pos = rng() % reference.size();
        auto id = reference[pos];
        auto dest = rng() % reference.size();
        reference.erase(reference.begin()+pos);
        reference.insert(reference.begin()+dest,id);
        auto packet = restart.publish({Move{id,"later",u32(dest)}, SetField{id,"priority",i64(i)}},i);
        check(sub.receive(packet) == Delivery::Applied && sub.view().ids("later") == reference);
        check(restart.retained_bytes() <= 128);
        Replica fresh(base,7);
        check(fresh.receive(restart.checkpoint()) == Delivery::Applied && fresh.ack() == sub.ack());
    }
    check(decode_frame(restart.resume(before).at(0)).snapshot);
    auto anchor = restart.head();
    std::string huge(max_frame_bytes/2, 'x');
    rejects([&] { restart.publish({SetField{1,"content",huge},SetField{2,"content",huge}},502); });
    check(restart.head() == anchor && restart.view().hash() == anchor.hash);
    for (u64 i = 0; i < 20; ++i) {
        u32 count = 0;
        while (count < 5) {
            auto first_id = 3+i*5+count;
            sub.receive(restart.publish({Splice{"later", u32(reference.size()), 0, {{first_id,"Task"}}}},503+i*6+count));
            reference.push_back(first_id);
            ++count;
        }
        sub.receive(restart.publish({Splice{"later",0,5,{}}},508+i*6));
        reference.erase(reference.begin(),reference.begin()+5);
        Replica fresh(base,7);
        check(fresh.receive(restart.checkpoint()) == Delivery::Applied);
        check(fresh.ack() == sub.ack() && sub.view().ids("later") == reference);
    }
}
