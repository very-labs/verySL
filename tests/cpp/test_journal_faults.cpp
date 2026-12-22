#include "vsl/storage/persistent.hpp"
#include "vsl/text/parser.hpp"
#include "../journal_faults/process.hpp"
#include "../journal_faults/wal.hpp"
#include <sqlite3.h>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace {
using namespace vsl;
using namespace vsl::compose;
using namespace vsl::live;
using namespace vsl::storage;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr u64 stream = 81, epoch = 9;
constexpr size_t chunk = 4096;

void require(bool ok, std::string_view what) {
    if (!ok) throw std::runtime_error(std::string(what));
}

template<class F> void rejected(std::string_view what, F f) {
    try { f(); }
    catch (const std::exception&) { return; }
    throw std::runtime_error("unexpectedly accepted " + std::string(what));
}

SharedSchema schema_for(std::string_view src = "Item : Row { text = \"\" }") {
    auto result = text::parse_text(src);
    require(!result.diags.has_errors(), "invalid test schema");
    return std::make_shared<Schema>(wire::FrozenModel(result.model).view());
}

const std::string payload(128 * 1024, 'a');
ChangeSet seed() { return {Splice{"q",0,0,{{1,"Item"}}}, SetField{1,"text",payload}}; }
ChangeSet append(size_t offset, std::string data = "b") { return {AppendText{1,"text",offset,std::move(data)}}; }

struct Directory {
    fs::path root;
    Directory() : root("journal faults " + std::to_string(std::random_device{}())) {
        require(fs::create_directory(root), "cannot reserve test directory");
    }
    std::string file(std::string_view name) const { return (root / name).generic_string() + ".db"; }
    ~Directory() {
        std::error_code ec;
        const auto actual = fs::canonical(root, ec);
        if (!ec && actual == fs::current_path(ec) / root && !ec) fs::remove_all(actual, ec);
    }
};

struct Sql {
    sqlite3* db = nullptr;
    explicit Sql(const std::string& path) {
        if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            throw std::runtime_error("cannot open fault fixture");
        }
    }
    ~Sql() { sqlite3_close(db); }
    Sql(const Sql&) = delete;
    Sql& operator=(const Sql&) = delete;
    void exec(const std::string& statement) {
        if (sqlite3_exec(db, statement.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(db));
        require(sqlite3_changes(db) == 1, "fault did not affect exactly one row");
    }
};

void interrupt(std::string_view scenario, const std::string& path) {
    if (scenario == "torn-wal") {
        journal_faults::WalFault fault;
        PersistentPublisher pub(open_sqlite(path), schema_for(), stream, epoch);
        fault.tear = fault.armed = true;
        pub.publish(append(payload.size(), payload), 20, "two");
        throw std::runtime_error("missed WAL write");
    }
    if (scenario == "partial-record") {
        Sql sql(path);
        sql.exec("PRAGMA cache_size=2; BEGIN IMMEDIATE; INSERT INTO vsl_storage(k,v) "
                 "SELECT 'log/0000000000000002',substr(v,1,length(v)/2) FROM vsl_storage "
                 "WHERE k='log/0000000000000001' AND length(v)>65536");
        require(sqlite3_db_cacheflush(sql.db) == SQLITE_OK, "cannot flush uncommitted pages");
        std::_Exit(journal_faults::crash_code);
    }
    bool armed = false;
    auto hook = [&](FaultPoint point) {
        if (!armed) return;
        if ((scenario.ends_with("-before") && point == FaultPoint::BeforeCommit) ||
            (scenario.ends_with("-after") && point == FaultPoint::AfterCommit) ||
            (scenario == "checkpoint-chunk" && point == FaultPoint::CheckpointChunk) ||
            (scenario == "rotation-done" && point == FaultPoint::AfterCompact))
            std::_Exit(journal_faults::crash_code);
    };
    auto schema = schema_for();
    auto db = open_sqlite(path, hook);
    if (scenario.starts_with("replica-")) {
        Publisher upstream(schema, stream, epoch, 0);
        upstream.publish(seed(), 10);
        auto bytes = upstream.publish(append(payload.size()), 20);
        PersistentReplica replica(db, schema, stream);
        armed = true;
        replica.receive(bytes);
    } else {
        PersistentPublisher pub(db, schema, stream, epoch);
        armed = true;
        if (scenario == "checkpoint-chunk") pub.checkpoint(chunk);
        else if (scenario.starts_with("checkpoint-")) {
            armed = false;
            pub.start_checkpoint(chunk);
            if (scenario == "checkpoint-staged") {
                require(!pub.step_checkpoint(1), "unexpected switch");
                std::_Exit(journal_faults::crash_code);
            }
            require(!pub.step_checkpoint(1024), "missing staging phase");
            require(!pub.step_checkpoint(1024), "missing verification phase");
            armed = true;
            pub.step_checkpoint();
        }
        else if (scenario.starts_with("rotation-")) pub.compact();
        else if (scenario == "acknowledged") {
            pub.publish(append(payload.size()), 20, "two");
            std::_Exit(journal_faults::crash_code);
        } else pub.publish(append(payload.size()), 20, "two");
    }
    throw std::runtime_error("missed injection point");
}

void elapsed(std::string_view scenario, Clock::time_point start) {
    std::cout << scenario << " recovery_us=" << std::chrono::duration_cast<std::chrono::microseconds>(
        Clock::now() - start).count() << '\n';
}

void crashes(const char* self, const Directory& dir, SharedSchema schema) {
    Publisher reference(schema, stream, epoch, 0);
    reference.publish(seed(), 10);
    auto first = reference.checkpoint();
    auto one = reference.head();
    auto second = reference.publish(append(payload.size()), 20);
    auto two = reference.head();
    reference.publish(append(payload.size()+1, "c"), 30);
    for (std::string_view scenario : {"partial-record", "torn-wal", "publish-before", "publish-after", "acknowledged",
              "checkpoint-chunk", "checkpoint-staged", "checkpoint-before", "checkpoint-after", "rotation-before", "rotation-after",
              "rotation-done", "replica-before", "replica-after"}) {
        auto path = dir.file(scenario);
        const bool replica = scenario.starts_with("replica-");
        const bool rotate = scenario.starts_with("rotation-");
        const bool checkpoint = scenario.starts_with("checkpoint-");
        if (replica) {
            PersistentReplica target(open_sqlite(path), schema, stream);
            require(target.receive(first).current == one, "initial replica seed");
        } else {
            PersistentPublisher pub(open_sqlite(path), schema, stream, epoch);
            pub.publish(seed(), 10, "one");
            if (checkpoint || rotate) {
                pub.checkpoint(chunk);
                pub.publish(append(payload.size()), 20, "two");
            }
            if (rotate) pub.publish(append(payload.size()+1,"c"), 30, "three");
        }
        journal_faults::crash_child(self, std::string(scenario), path);
        const bool latest = checkpoint || rotate || scenario.ends_with("-after") || scenario == "acknowledged";
        const Ack expected = rotate ? reference.head() : latest ? two : one;
        auto start = Clock::now();
        if (replica) {
            PersistentReplica target(open_sqlite(path), schema, stream);
            require(target.ack() == expected, scenario);
            elapsed(scenario, start);
            require(target.receive(second).delivery == (latest ? Delivery::Duplicate : Delivery::Applied), scenario);
            require(target.ack() == two && target.view().read_text(1,"text",0) == payload+"b", scenario);
        } else {
            PersistentPublisher pub(open_sqlite(path), schema, stream, epoch);
            require(pub.head() == expected, scenario);
            elapsed(scenario, start);
            require(pub.durable_ack() == expected && pub.watermark() == expected.cursor, scenario);
            if (checkpoint) {
                require(pub.stats().replayed_records == (scenario == "checkpoint-after" ? 0u : 1u), scenario);
                pub.checkpoint(65536);
                pub.compact();
            }
            if (rotate) require(pub.stats().log_records == (scenario == "rotation-before" ? 3u : 2u), scenario);
            require(pub.view().read_text(1,"text",0) == payload + (rotate ? "bc" : latest ? "b" : ""), scenario);
            if (!rotate) {
                pub.publish(append(payload.size()), 20, "two");
                require(pub.head() == two, scenario);
                pub.publish(append(payload.size()+1,"c"), 30, "three");
            }
            require(pub.head() == reference.head(), scenario);
        }
    }
}

void corruption(const Directory& dir, SharedSchema schema) {
    auto seeded = [&](std::string_view name, std::string tail = "b", bool checkpoint = false) {
        auto path = dir.file(name);
        PersistentPublisher pub(open_sqlite(path), schema, stream, epoch);
        pub.publish(seed(), 10);
        pub.publish(append(payload.size(), tail), 20);
        if (checkpoint) pub.checkpoint(chunk);
        return path;
    };
    auto damage = [&](std::string_view name, const std::string& sql, bool checkpoint = false) {
        auto path = seeded(name, "b", checkpoint);
        Sql(path).exec(sql);
        rejected(name, [&]{ PersistentPublisher pub(open_sqlite(path), schema, stream, epoch); });
    };
    damage("committed truncation", "UPDATE vsl_storage SET v=substr(v,1,length(v)/2) WHERE k='log/0000000000000002'");
    damage("damaged first record", "UPDATE vsl_storage SET v=zeroblob(length(v)) WHERE k='log/0000000000000001'");
    damage("revision hole", "DELETE FROM vsl_storage WHERE k='log/0000000000000001'");
    damage("revision swap", "UPDATE vsl_storage SET v=(SELECT v FROM vsl_storage WHERE k='log/0000000000000002') "
                            "WHERE k='log/0000000000000001'");
    damage("missing head", "DELETE FROM vsl_storage WHERE k='head'");
    damage("checkpoint corruption", "UPDATE vsl_storage SET v=zeroblob(length(v)) WHERE k='checkpoint_alt/0000000000000000'", true);
    damage("missing manifest", "DELETE FROM vsl_storage WHERE k='manifest'", true);
    damage("damaged covered history", "UPDATE vsl_storage SET v=zeroblob(length(v)) WHERE k='log/0000000000000001'", true);
    auto donor = seeded("donor", "z");
    damage("same revision different digest", "ATTACH DATABASE '" + donor + "' AS donor; UPDATE main.vsl_storage "
           "SET v=(SELECT v FROM donor.vsl_storage WHERE k='log/0000000000000002') WHERE k='log/0000000000000002'");
    auto old = dir.file("old head");
    {
        PersistentPublisher pub(open_sqlite(old), schema, stream, epoch);
        pub.publish(seed(),10);
    }
    damage("old head hiding a committed record", "ATTACH DATABASE '" + old + "' AS donor; UPDATE main.vsl_storage "
           "SET v=(SELECT v FROM donor.vsl_storage WHERE k='head') WHERE k='head'");
    auto receipt = dir.file("missing receipt");
    {
        PersistentPublisher pub(open_sqlite(receipt), schema, stream, epoch);
        pub.publish(seed(),10,"txn");
    }
    Sql(receipt).exec("DELETE FROM vsl_storage WHERE k='op/txn'");
    rejected("missing operation receipt", [&]{ PersistentPublisher pub(open_sqlite(receipt), schema, stream, epoch); });
}

void replica_history(const Directory& dir, SharedSchema schema) {
    auto path = dir.file("replica history");
    Publisher source(schema, stream, epoch, 0), other(schema, stream, epoch, 0), stale(schema, stream, epoch-1, 0);
    source.publish(seed(),10);
    auto accepted = source.head();
    {
        PersistentReplica replica(open_sqlite(path), schema, stream);
        require(replica.receive(source.checkpoint()).delivery == Delivery::Applied, "initial snapshot");
        replica.checkpoint(chunk);
        replica.compact();
    }
    stale.publish(seed(),10);
    other.publish({Splice{"q",0,0,{{1,"Item"}}}},10);
    source.publish(append(payload.size()),20);
    auto skipped = source.publish(append(payload.size()+1,"c"),30);
    {
        PersistentReplica replica(open_sqlite(path), schema, stream);
        require(replica.receive(skipped).reason == SyncReason::MissingRevision, "non-contiguous revision");
        require(replica.receive(stale.checkpoint()).delivery == Delivery::Stale, "old epoch snapshot");
        require(replica.receive(other.checkpoint()).reason == SyncReason::Diverged, "divergent snapshot");
        require(replica.ack() == accepted && replica.durable_ack() == accepted, "bad history advanced ack");
    }
    PersistentReplica reopened(open_sqlite(path), schema, stream);
    require(reopened.ack() == accepted && reopened.view().read_text(1,"text",0) == payload, "replica rollback");
}

void identities(const Directory& dir, SharedSchema schema) {
    auto path = dir.file("scoped");
    Options options;
    options.scope = {"host-a", "user-a", "topic-a", 2};
    Ack expected;
    Packet original;
    {
        PersistentPublisher pub(open_sqlite(path), schema, stream, epoch, options);
        original = pub.publish(seed(), 10, "txn");
        expected = pub.head();
        require(pub.publish(seed(), 10, "txn") == original && pub.stats().log_records == 1, "duplicate commit");
        pub.checkpoint(chunk);
        pub.compact();
    }
    auto wrong = [&](std::string_view why, SharedSchema s, u64 id, u64 e, Options o) {
        rejected(why, [&]{ PersistentPublisher pub(open_sqlite(path), s, id, e, o); });
    };
    wrong("schema mismatch", schema_for("Item : Row { other = 1 }"), stream, epoch, options);
    wrong("stream mismatch", schema, stream+1, epoch, options);
    wrong("older epoch", schema, stream, epoch-1, options);
    wrong("stale journal", schema, stream, epoch+1, options);
    auto limited = options;
    limited.limits.bytes = chunk;
    wrong("checkpoint over byte budget", schema, stream, epoch, limited);
    limited = options;
    limited.limits.items = 0;
    wrong("checkpoint over item budget", schema, stream, epoch, limited);
    for (auto scope : {Scope{"host-b","user-a","topic-a",2}, Scope{"host-a","user-b","topic-a",2},
                       Scope{"host-a","user-a","topic-b",2}, Scope{"host-a","user-a","topic-a",3}}) {
        auto changed = options;
        changed.scope = scope;
        wrong("scope mismatch", schema, stream, epoch, changed);
    }
    rejected("wrong role", [&]{ PersistentReplica replica(open_sqlite(path), schema, stream, options); });
    PersistentPublisher pub(open_sqlite(path), schema, stream, epoch, options);
    require(pub.head() == expected && pub.publish(seed(),10,"txn") == original, "receipt lost after compaction");
    rejected("changed cursor", [&]{ pub.publish(seed(),11,"txn"); });
    rejected("changed payload", [&]{ pub.publish(append(payload.size()),10,"txn"); });
    require(pub.head() == expected && pub.stats().log_records == 0, "duplicate changed head or history");
}

void generations(const Directory& dir, SharedSchema schema) {
    auto path = dir.file("generations");
    size_t chunks = 0;
    auto db = open_sqlite(path,[&](FaultPoint point) {
        if (point == FaultPoint::CheckpointChunk) ++chunks;
    });
    PersistentPublisher pub(db,schema,stream,epoch);
    pub.publish(seed(),10,"one");
    rejected("step without checkpoint", [&]{ pub.step_checkpoint(); });
    pub.start_checkpoint(chunk);
    rejected("duplicate start", [&]{ pub.start_checkpoint(chunk); });
    rejected("empty batch", [&]{ pub.step_checkpoint(0); });
    require(!pub.step_checkpoint(2) && chunks == 2, "staging batch budget");
    pub.publish(append(payload.size()),20,"two");
    pub.advance(30);
    while (pub.checkpoint_pending()) {
        chunks = 0;
        auto done = pub.step_checkpoint(2);
        require(chunks <= 2 && done == !pub.checkpoint_pending(), "bad checkpoint progress");
    }
    pub.compact();
    require(pub.stats().log_records == 2, "compacted past freeze");
    auto check = [&](u64 replayed) {
        PersistentPublisher reopened(open_sqlite(path),schema,stream,epoch);
        require(reopened.head() == pub.head() && reopened.watermark() == 30 &&
                reopened.stats().replayed_records == replayed && reopened.view().read_text(1,"text",0) == payload+"b",
                "checkpoint lost concurrent publish");
    };
    check(2);
    pub.start_checkpoint(chunk);
    require(!pub.step_checkpoint(12), "premature checkpoint switch");
    pub.cancel_checkpoint();
    check(2);
    pub.start_checkpoint(chunk);
    require(!pub.step_checkpoint(1024), "premature checkpoint switch");
    Sql(path).exec("UPDATE vsl_storage SET v=zeroblob(length(v)) WHERE k='checkpoint/0000000000000000'");
    rejected("staged corruption", [&]{ while (!pub.step_checkpoint(2)) {} });
    require(!pub.checkpoint_pending(), "failed generation still active");
    check(2);
    PersistentPublisher other(open_sqlite(path),schema,stream,epoch);
    other.start_checkpoint(chunk);
    pub.start_checkpoint(65536);
    rejected("superseded generation", [&]{ other.step_checkpoint(); });
    while (!pub.step_checkpoint(2)) {}
    check(0);
    pub.checkpoint(65536);
    pub.compact();
    check(0);

    auto replica_db = open_memory();
    PersistentReplica replica(replica_db,schema,stream);
    require(replica.receive(pub.checkpoint_packet()).delivery == Delivery::Applied, "replica bootstrap");
    replica.start_checkpoint(chunk);
    require(!replica.step_checkpoint(1), "early replica switch");
    auto delta = pub.publish(append(payload.size()+1,"c"),40);
    require(replica.receive(delta).delivery == Delivery::Applied, "receive during checkpoint");
    while (!replica.step_checkpoint()) {}
    replica.compact();
    PersistentReplica reopened(replica_db,schema,stream);
    require(reopened.ack() == pub.head() && reopened.stats().replayed_records == 1, "lost replica suffix");
    replica.start_checkpoint(chunk);
    require(!replica.step_checkpoint(1), "early replica replacement");
    pub.publish(append(payload.size()+2,"d"),50);
    auto reader = replica.reader();
    auto writer = pub.begin_checkpoint();
    while (!writer.done()) require(reader.append(writer.next(chunk)).delivery == Delivery::Applied, "read replacement");
    require(replica.install(reader).delivery == Delivery::Applied && !replica.checkpoint_pending(), "obsolete stage");
    replica.checkpoint(65536);
    require(PersistentReplica(replica_db,schema,stream).ack() == pub.head(), "replacement recovery");
}

void disk_full(const Directory& dir, SharedSchema schema) {
    auto path = dir.file("full");
    Ack prior;
    {
        PersistentPublisher pub(open_sqlite(path), schema, stream, epoch);
        pub.publish({Splice{"q",0,0,{{1,"Item"}}}},10,"small");
        prior = pub.head();
    }
    {
        journal_faults::WalFault fault;
        auto db = open_sqlite(path);
        PersistentPublisher pub(db, schema, stream, epoch);
        fault.armed = true;
        rejected("write with SQLITE_FULL", [&]{ pub.publish(append(0,payload),20,"large"); });
        fault.armed = false;
        require(fault.failed, "missed SQLITE_FULL injection");
        require(pub.head() == prior && pub.durable_ack() == prior && pub.view().text_size(1,"text") == 0,
                "out-of-space advanced the publisher");
    }
    PersistentPublisher pub(open_sqlite(path), schema, stream, epoch);
    require(pub.head() == prior, "out-of-space damaged durable head");
    pub.publish(append(0,payload),20,"large");
    require(pub.head().revision == prior.revision+1 && pub.view().read_text(1,"text",0) == payload,
            "retry after disk full");
}
}

int main(int argc, char** argv) {
    try {
        if (argc == 3) interrupt(argv[1], argv[2]);
        require(argc == 1, "unexpected arguments");
        Directory dir;
        auto schema = schema_for();
        crashes(argv[0], dir, schema);
        replica_history(dir, schema);
        identities(dir, schema);
        generations(dir, schema);
        disk_full(dir, schema);
        corruption(dir, schema);
        std::cout << "journal fault checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << "journal fault test failed: " << error.what() << '\n';
        return 1;
    }
}
