#include "vsl/live/checkpoint.hpp"
#include "vsl/text/parser.hpp"
#include <algorithm>
#include <chrono>
#include <iostream>
#ifdef __APPLE__
#include <malloc/malloc.h>
#endif

static long long heap_bytes() {
#ifdef __APPLE__
    malloc_statistics_t stats{};
    malloc_zone_statistics(nullptr, &stats);
    return static_cast<long long>(stats.size_in_use);
#else
    return -1;
#endif
}

using namespace vsl;
using namespace vsl::compose;
using Clock = std::chrono::steady_clock;
int main() {
    auto schema = text::parse_text("Task : Row { priority = 0, content = \"\" }");
    if (schema.diags.has_errors()) return 1;
    auto view = wire::FrozenModel(schema.model).view();
    auto desc = std::make_shared<Schema>(view);
    for (size_t prefix : {0,65536,1048576,16777216}) {
        live::Publisher pub(desc,1,1,65536,live::Encoding::Named,{32*1024*1024,3});
        live::Replica sub(desc,1);
        pub.publish({Splice{"pending",0,0,{{1,"Task"}}},SetField{1,"content",std::string{}}},1);
        if (sub.receive(pub.checkpoint()) != live::Delivery::Applied) return 12;
        u64 cursor = 1;
        for (size_t i=0; i<prefix; i+=65536) {
            auto frame = pub.publish({AppendText{1,"content",i,std::string(65536,'z')}},++cursor);
            if (sub.receive(frame)!=live::Delivery::Applied) return 13;
        }
        std::vector<double> samples;
        std::string suffix(64,'s');
        for (size_t i=0; i<4096; ++i) {
            auto start = Clock::now();
            auto offset = prefix+i*64;
            auto frame = pub.publish({AppendText{1,"content",offset,suffix}},++cursor);
            if (sub.receive(frame)!=live::Delivery::Applied || sub.view().read_text(1,"content",offset)!=suffix) return 14;
            samples.push_back(std::chrono::duration<double,std::micro>(Clock::now()-start).count());
        }
        std::sort(samples.begin(),samples.end());
        std::cout << "prefix_B=" << prefix << " append64_us_p50=" << samples[2048]
                  << " p95=" << samples[3891] << " p99=" << samples[4055] << '\n';
    }
    for (bool append : {false,true}) {
        live::Publisher pub(desc,1,1,65536);
        live::Replica sub(desc,1);
        pub.publish({Splice{"pending",0,0,{{1,"Task"}}}},1);
        if (sub.receive(pub.checkpoint()) != live::Delivery::Applied) return 9;
        std::string text, suffix(64,'x');
        size_t bytes = 0;
        auto begin = Clock::now();
        for (u64 i=2; i<=1025; ++i) {
            auto offset = text.size();
            text += suffix;
            auto packet = append ? pub.publish({AppendText{1,"content",offset,suffix}},i)
                                 : pub.publish({SetField{1,"content",text}},i);
            bytes += packet.size();
            if (sub.receive(packet) != live::Delivery::Applied) return 10;
        }
        auto ms = std::chrono::duration<double,std::milli>(Clock::now()-begin).count();
        if (sub.ack()!=pub.head() || std::get<std::string>(sub.view().get(1,"content"))!=text) return 11;
        std::cout << "text_mode=" << (append ? "append" : "set") << " bytes=" << bytes
                  << " retained=" << pub.retained_bytes() << " roundtrip_ms=" << ms << '\n';
    }
    {
        EditLayer layer(desc);
        const auto before = heap_bytes();
        Splice initial{"pending",0,0,{}};
        for (u32 i = 1; i <= 1000000; ++i) initial.insert.push_back({i,"Task"});
        layer.apply({std::move(initial)});
        const auto after = heap_bytes();
        if (std::get<i64>(layer.get(1000000,"priority")) != 0) return 8;
        if (before >= 0) std::cout << "local_rows=1000000 heap_B=" << after-before << '\n';
    }
    for (u32 rows : {100000,1000000}) {
        live::Publisher pub(desc,1,1,0,live::Encoding::Adaptive,{64*1024*1024,1100010});
        u64 cursor = 0;
        for (u32 start = 0; start < rows; start += 100000) {
            Splice add{"pending",start,0,{}};
            for (u32 i=1; i<=100000; ++i) add.insert.push_back({start+i,"Task"});
            ChangeSet changes;
            changes.emplace_back(std::move(add));
            pub.publish(std::move(changes),++cursor);
        }
        auto measure = [&] {
            ++cursor;
            auto start = Clock::now();
            pub.publish({SetField{1,"priority",i64(cursor)}},cursor);
            return std::chrono::duration<double,std::micro>(Clock::now()-start).count();
        };
        measure();
        std::vector<live::CheckpointWriter> pending;
        pending.reserve(4);
        auto baseline = heap_bytes();
        for (int i=1; i<=4; ++i) {
            pending.push_back(pub.begin_checkpoint());
            auto first = measure();
            auto next = measure();
            auto heap = heap_bytes();
            std::cout << "rows=" << rows << " pinned_versions=" << i << " first_us=" << first
                      << " next_us=" << next;
            if (baseline >= 0) std::cout << " extra_heap_B=" << heap-baseline;
            std::cout << '\n';
        }
        auto pinned = pub.begin_checkpoint();
        auto start = Clock::now();
        pub.publish({Splice{"pending",rows/2,1,{{u64(rows)+1,"Task"}}}},++cursor);
        auto elapsed = std::chrono::duration<double,std::micro>(Clock::now()-start).count();
        std::cout << "rows=" << rows << " pinned_replace_us=" << elapsed;
        if (baseline >= 0) std::cout << " total_extra_heap_B=" << heap_bytes()-baseline;
        std::cout << '\n';
        if (rows == 1000000) {
            for (u32 begin=0; begin<100000; begin+=10000) {
                ChangeSet batch;
                for (u32 j=1; j<=10000; ++j)
                    batch.emplace_back(SetField{(begin+j)*10,"priority",i64(j)});
                pub.publish(std::move(batch),++cursor);
            }
            std::vector<double> times;
            times.reserve(256);
            for (u32 i=0; i<256; ++i) {
                auto held = pub.begin_checkpoint();
                auto id = 10*(1+i*313);
                auto t = Clock::now();
                ++cursor;
                pub.publish({SetField{id,"priority",i64(cursor)}},cursor);
                times.push_back(std::chrono::duration<double,std::micro>(Clock::now()-t).count());
            }
            std::sort(times.begin(),times.end());
            std::cout << "pinned_rows=" << rows << " overrides=100001 first_us_p50/95/99="
                      << times[127] << '/' << times[243] << '/' << times[253] << '\n';
        }
    }
    for (auto mode : {live::Encoding::Named, live::Encoding::Adaptive}) {
      for (u32 n : {10, 100, 1000, 100000}) {
        live::Publisher pub(desc, 1, 1, 65536, mode);
        live::Replica sub(desc, 1);
        const auto before = heap_bytes();
        Splice initial{"pending", 0, 0, {}};
        for (u32 i = 1; i <= n; ++i) initial.insert.push_back({i, "Task"});
        auto start = Clock::now();
        pub.publish({std::move(initial)}, 1);
        const auto after = heap_bytes();
        auto snapshot = pub.checkpoint();
        if (sub.receive(snapshot) != live::Delivery::Applied) return 2;
        double init = std::chrono::duration<double, std::milli>(Clock::now()-start).count();
        std::vector<double> send, receive;
        size_t bytes = 0;
        for (int i = 0; i < 1050; ++i) {
            auto a = Clock::now();
            auto packet = pub.publish({SetField{n, "priority", i64(i)}}, i+2);
            auto b = Clock::now();
            if (sub.receive(packet) != live::Delivery::Applied) return 3;
            auto c = Clock::now();
            if (i < 50) continue;
            send.push_back(std::chrono::duration<double, std::micro>(b-a).count());
            receive.push_back(std::chrono::duration<double, std::micro>(c-b).count());
            bytes += packet.size();
        }
        if (sub.ack() != pub.head() || pub.retained_bytes() > 65536 ||
            std::get<i64>(sub.view().get(n,"priority")) != 1049) return 4;
        std::cout << (mode == live::Encoding::Named ? "named " : "adaptive ")
                  << "rows=" << n << " init_ms=" << init << " snapshot_B=" << snapshot.size()
                  << " delta_B=" << double(bytes)/send.size();
        auto stats = [](const char* label, auto& samples) {
            std::sort(samples.begin(), samples.end());
            std::cout << ' ' << label << "_us_p50/95/99=" << samples[499] << '/' << samples[949] << '/' << samples[989];
        };
        if (before >= 0) std::cout << " sender_heap_B=" << after-before;
        stats("publish", send); stats("receive", receive);
        std::vector<double> append, pop;
        for (u64 i = 0; i < 1000; ++i) {
            auto a = Clock::now();
            auto push = pub.publish({Splice{"pending", n, 0, {{n+i+1, "Task"}}}}, 2000+i*2);
            auto b = Clock::now();
            auto remove = pub.publish({Splice{"pending", 0, 1, {}}}, 2001+i*2);
            auto c = Clock::now();
            if (sub.receive(push) != live::Delivery::Applied || sub.receive(remove) != live::Delivery::Applied) return 5;
            append.push_back(std::chrono::duration<double, std::micro>(b-a).count());
            pop.push_back(std::chrono::duration<double, std::micro>(c-b).count());
        }
        live::Replica restored(view,1);
        restored.receive(pub.checkpoint());
        if (restored.ack() != sub.ack() || restored.view().ids("pending").front() != 1001) return 6;
        stats("append", append); stats("pop", pop);
        ChangeSet updates;
        for (u64 i = 1001; i <= 1000 + std::min(n,100u); ++i) {
            updates.emplace_back(SetField{i,"content",std::string("ready")});
            updates.emplace_back(SetField{i,"priority",i64(7)});
        }
        auto batch = pub.publish(std::move(updates),4000);
        if (sub.receive(batch) != live::Delivery::Applied || sub.ack() != pub.head()) return 7;
        std::cout << " batch_B=" << batch.size();
        std::cout << '\n';
      }
    }
}
