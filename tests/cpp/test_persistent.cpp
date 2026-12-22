#include "vsl/storage/persistent.hpp"
#include "vsl/text/parser.hpp"
#include <filesystem>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::storage;
using namespace vsl::compose;
using live::Delivery;
struct Cached final : Store {
    Backend cache = open_memory();
    bool full = false;
    Durability durability() const noexcept override { return Durability::FileCache; }
    void transaction(const std::function<void(Transaction&)>& fn) override { cache->transaction(fn); }
    void flush() override { if (full) throw Error("injected flush failure"); }
};
void check(bool ok) { if (!ok) throw Error("persistent invariant failed"); }
template<class F> void rejects(F f) {
    try { f(); } catch (const std::exception&) { return; }
    throw Error("expected rejection");
}
struct Probe final : Store {
    Backend storage = open_memory();
    size_t logs = 0, indexes = 0;
    struct Read final : Transaction {
        Probe& probe;
        Transaction& tx;
        Read(Probe& p, Transaction& t) : probe(p), tx(t) {}
        std::optional<Packet> get(std::string_view k) override {
            probe.logs += k.starts_with("log/");
            probe.indexes += k.starts_with("visible/");
            return tx.get(k);
        }
        void put(std::string_view, std::span<const u8>) override { throw Error("read only"); }
        void erase(std::string_view) override { throw Error("read only"); }
        bool empty() override { return tx.empty(); }
        u64 count(std::string_view k) override { return tx.count(k); }
    };
    Durability durability() const noexcept override { return Durability::Memory; }
    void transaction(const std::function<void(Transaction&)>& fn) override { storage->transaction(fn); }
    void read_transaction(const std::function<void(Transaction&)>& fn) override {
        storage->read_transaction([&](Transaction& tx) { Read read(*this,tx); fn(read); });
    }
    void flush() override {}
};
void sparse_resume(SharedSchema schema, const Splice& first, const SetField& set) {
    auto db = std::make_shared<Probe>();
    Options options;
    options.max_resume_records = 1;
    PersistentPublisher pub(db,schema,1,2,options);
    auto base = pub.head();
    auto packet = pub.publish({first},1);
    auto middle = pub.head();
    const u64 count = std::getenv("VSL_TEST_MILLION") ? 1000000 : 10000;
    for (u64 i = 0; i < count; i += 1000) {
        std::vector<Commit> batch;
        for (u64 j = 0; j < 1000; ++j) batch.push_back({{},i+j+2,{}});
        pub.publish_batch(std::move(batch));
    }
    auto last = pub.publish({set},count+2);
    auto t = std::chrono::steady_clock::now();
    auto batch = pub.resume(base,{SIZE_MAX,100});
    auto elapsed = std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-t).count();
    check(batch.has_more && batch.next == middle && batch.required_bytes == last.size());
    check(db->logs == 1 && db->indexes == 2 && *batch.packets.front() == packet);
    std::cout << count << " watermarks, " << db->logs << " log, " << db->indexes << " indexes, " << elapsed << " us\n";
    check(pub.resume(base,{0,100}).required_bytes == packet.size() && db->logs == 1);
    check(pub.resume(base,{SIZE_MAX,0}).reason == live::SyncReason::BudgetExceeded && db->logs == 1);
    check(pub.resume(middle,{SIZE_MAX,1}).next == pub.head() && db->logs == 2);
    middle.hash ^= 1;
    check(pub.resume(middle,{SIZE_MAX,1}).reason == live::SyncReason::BaseMismatch);
}
void legacy_head(Transaction& tx) {
    auto bytes = tx.get("head").value();
    bytes.resize(8+3*64+6*8);
    u64 hash = 14695981039346656037ULL;
    for (auto b : bytes) hash = (hash ^ b)*1099511628211ULL;
    for (int i = 0; i < 8; ++i, hash >>= 8) bytes.push_back(static_cast<u8>(hash));
    tx.put("head",bytes);
    for (auto prefix : {"receipt/","visible/","checkpoint_alt/"}) {
        std::vector<std::string> keys;
        tx.visit_keys(prefix,[&](auto name) { keys.emplace_back(name); });
        for (auto& key : keys) tx.erase(key);
    }
    tx.erase("staging");
}
void receipt_tests(Backend db, SharedSchema schema, const Splice& first, const SetField& set) {
    PersistentPublisher p(db,schema,1,2);
    auto old = p.publish({first},1,"z");
    p.advance(2,"a");
    p.checkpoint();
    p.checkpoint();
    p.compact();
    auto before = p.head();
    const std::string id("b\0b",3);
    auto next = p.publish({set},3,id);
    db->transaction(legacy_head);
    PersistentPublisher migrated(db,schema,1,2);
    auto stats = migrated.stats();
    check(stats.receipt_count == 3 && stats.oldest_receipt_cursor == 1 && stats.receipt_bytes > old.size()+next.size());
    check(migrated.publish({first},1,"z") == old);
    auto result = migrated.resume(before,{SIZE_MAX,1});
    check(result.packets.size() == 1 && *result.packets.front() == next);
    check(migrated.release_receipts_through(1) == 1 && migrated.release_receipts_through(1) == 0);
    check(migrated.stats().oldest_receipt_cursor == 2 && migrated.stats().receipt_bytes < stats.receipt_bytes);
    rejects([&] { migrated.release_receipts_through(0); });
    rejects([&] { migrated.release_receipts_through(4); });
    rejects([&] { migrated.publish({first},1,"z"); });
    rejects([&] { migrated.publish_batch({{{set},4,"fresh"},{{first},1,"z"}}); });
    check(migrated.publish({set},3,id) == next && migrated.watermark() == 3);
    check(migrated.release_receipts_through(3) == 2 && !migrated.stats().receipt_bytes);
    PersistentPublisher reopened(db,schema,1,2);
    check(!reopened.stats().receipt_count && reopened.stats().released_through == 3);
    rejects([&] { reopened.publish({set},3,id); });
    reopened.advance(4,id);
    PersistentPublisher reused(db,schema,1,2);
    reused.advance(4,id);
    rejects([&] { reused.publish({set},3,id); });
    db->transaction([](Transaction& tx) { tx.erase("visible/0000000000000002"); });
    rejects([&] { PersistentPublisher corrupt(db,schema,1,2); });
}
int main() {
    auto parsed = text::parse_text("Task : Row { priority = 0, content = \"default\" }");
    auto schema = std::make_shared<Schema>(wire::FrozenModel(parsed.model).view());
    auto first = Splice{"tasks",0,0,{{1,"Task"}}};
    auto set = SetField{1,"priority",i64(3)};
    sparse_resume(schema,first,set);
    receipt_tests(open_memory(),schema,first,set);
    auto store = open_memory();
    PersistentPublisher pub(store,schema,1,2);
    auto base = pub.head();
    auto packet = pub.publish({first},1,"first");
    pub.advance(2,"empty");
    check(pub.head().cursor == 1 && pub.watermark() == 2 && pub.durable_ack() == Ack{});
    check(pub.publish({first},1,"first") == packet);
    rejects([&] { pub.publish({set},1,"first"); });
    rejects([&] { pub.publish_batch({{{set},3,"a"},{{set},3,"b"}}); });
    check(pub.watermark() == 2 && pub.stats().log_records == 2);
    pub.checkpoint(96);
    auto next = pub.publish_batch({{{set},3,"a"},{{},4,"b"}});
    check(!next[0].empty() && next[1].empty());
    PersistentPublisher reopened(store,schema,1,2);
    check(reopened.stats().replayed_records == 2 && reopened.head() == pub.head());
    check(reopened.watermark() == 4 && reopened.stats().checkpoint_chunks > 1);
    auto page = reopened.read(0,{1,100});
    check(page.has_more && page.records.empty() && page.required_bytes > 1);
    check(reopened.read(0,{SIZE_MAX,2}).next == 2);
    check(reopened.read_after_cursor(2,{SIZE_MAX,1}).next == 3);
    auto batch = reopened.resume(base,{SIZE_MAX,1});
    check(batch.has_more && batch.packets.size() == 1 && *batch.packets.front() == packet);
    check(reopened.resume(batch.next,{SIZE_MAX,10}).next == pub.head());
    reopened.compact();
    check(reopened.stats().log_records == 2 && reopened.read(0,{1000,10}).expired);
    rejects([&] { pub.advance(5); });
    check(PersistentPublisher(store,schema,1,2).publish({first},1,"first") == packet);
    rejects([&] { PersistentPublisher other(store,schema,1,3); });
    Options opt;
    opt.scope.permission_version = 42;
    rejects([&] { PersistentPublisher other(store,schema,1,2,opt); });
    auto copy = open_memory();
    PersistentReplica replica(copy,schema,1);
    auto writer = reopened.begin_checkpoint();
    auto reader = replica.reader();
    while (!writer.done()) check(reader.append(writer.next(96)).delivery == Delivery::Applied);
    check(replica.install(reader).delivery == Delivery::Applied);
    check(PersistentReplica(copy,schema,1).ack() == pub.head());
    Options small;
    small.limits.items = 0;
    PersistentReplica limited(open_memory(),schema,1,small);
    check(limited.receive(pub.checkpoint_packet()).reason == live::SyncReason::BudgetExceeded);
    check(limited.ack().epoch == 0 && limited.received_ack() == pub.head());
    auto segments = open_memory();
    Options segmented;
    segmented.segment_records = 2;
    PersistentPublisher rotating(segments,schema,1,2,segmented);
    for (u64 i = 1; i < 6; ++i) rotating.advance(i*10);
    rotating.rotate(1);
    check(rotating.read_after_cursor(10,{SIZE_MAX,10}).expired);
    check(rotating.read_after_cursor(20,{SIZE_MAX,10}).records.size() == 3);
    check(PersistentPublisher(segments,schema,1,2,segmented).watermark() == 50);
    bool fail = false;
    auto injected = open_memory([&](FaultPoint p) {
        if (fail && p == FaultPoint::BeforeCommit) throw Error("injected failure");
    });
    PersistentPublisher rollback(injected,schema,1,2);
    fail = true;
    rejects([&] { rollback.publish({first},1,"one"); });
    check(rollback.head() == base && rollback.stats().log_records == 0);
    fail = false;
    check(rollback.publish({first},1,"one") == packet);
    fail = true;
    rejects([&] { rollback.release_receipts_through(1); });
    fail = false;
    check(rollback.stats().receipt_count == 1 && rollback.publish({first},1,"one") == packet);
    auto cached = std::make_shared<Cached>();
    PersistentPublisher cached_pub(cached,schema,1,2);
    check(cached_pub.flush() == base);
    cached_pub.publish({first},1);
    cached->full = true;
    rejects([&] { cached_pub.flush(); });
    check(cached_pub.durable_ack() == base);
    cached->full = false;
    check(cached_pub.flush() == cached_pub.head());
    rollback.checkpoint();
    injected->transaction([](Transaction& tx) { tx.erase("checkpoint_alt/0000000000000000"); });
    rejects([&] { rollback.compact(); });
    check(rollback.stats().log_records == 1);
    auto path = std::filesystem::temp_directory_path() / ("persistent test " + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".db");
    {
        PersistentReplica disk(open_sqlite(path.string()),schema,1);
        check(disk.receive(pub.checkpoint_packet()).delivery == Delivery::Applied);
        check(disk.flush() == pub.head());
        disk.checkpoint();
        disk.compact();
    }
    check(PersistentReplica(open_sqlite(path.string()),schema,1).durable_ack() == pub.head());
    std::filesystem::remove(path);
    receipt_tests(open_sqlite(path.string()),schema,first,set);
    std::filesystem::remove(path);
}
