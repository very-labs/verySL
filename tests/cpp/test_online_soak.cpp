#include <vsl/storage/persistent.hpp>
#include <vsl/text/parser.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

using namespace vsl;
using namespace vsl::compose;
using namespace vsl::storage;
using live::Delivery;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

namespace {
void check(bool ok, const char* where) {
    if (!ok) throw std::runtime_error(where);
}
struct Files {
    fs::path dir = "online-soak-" + std::to_string(Clock::now().time_since_epoch().count());
    Files() { check(fs::create_directory(dir), "unique test directory"); }
    ~Files() {
        std::error_code ec;
        for (auto db : {"publisher", "replica"}) {
            for (auto suffix : {"", "-wal", "-shm", "-journal"}) fs::remove(dir / (std::string(db) + suffix), ec);
        }
        fs::remove(dir, ec);
    }
};
struct Interrupted {};
struct Injection {
    bool armed = false;
    void operator()(FaultPoint point) {
        if (armed && point == FaultPoint::BeforeCommit) {
            armed = false;
            throw Interrupted{};
        }
    }
};
void transfer(PersistentPublisher& pub, PersistentReplica& peer, Injection& fault) {
    auto before = peer.ack();
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto reader = peer.reader();
        auto writer = pub.begin_checkpoint();
        while (!writer.done()) {
            auto part = writer.next(1024);
            check(reader.append(part).delivery == Delivery::Applied, "checkpoint chunk");
            check(reader.append(part).delivery == Delivery::Duplicate, "duplicate chunk");
        }
        fault.armed = attempt == 0;
        try {
            check(peer.install(reader).delivery == Delivery::Applied && attempt == 1, "checkpoint install");
        } catch (Interrupted&) {
            check(!attempt && peer.ack() == before && peer.durable_ack() == before, "checkpoint rollback");
        }
    }
    check(peer.durable_ack() == pub.head(), "checkpoint convergence");
}
void catch_up(PersistentPublisher& pub, PersistentReplica& peer, Injection& fault) {
    bool inject = true;
    while (peer.ack() != pub.head()) {
        auto batch = pub.resume(peer.durable_ack(), {16384, 3});
        check(!batch.packets.empty() && batch.packets.size() <= 3 && batch.bytes <= 16384, "bounded resume");
        if (batch.packets.size() > 1) {
            auto before = peer.ack();
            check(peer.receive(*batch.packets[1]).delivery == Delivery::Resync && peer.ack() == before, "out of order");
        }
        for (auto& packet : batch.packets) {
            if (inject) {
                auto before = peer.ack();
                fault.armed = true;
                try {
                    peer.receive(*packet);
                    throw std::runtime_error("expected interrupted receive");
                } catch (Interrupted&) {
                    check(peer.durable_ack() == before && peer.ack() == before, "receive rollback");
                }
                inject = false;
            }
            check(peer.receive(*packet).delivery == Delivery::Applied, "receive");
            check(peer.receive(*packet).delivery == Delivery::Duplicate, "duplicate frame");
        }
        check(peer.durable_ack() == batch.next, "batch boundary");
    }
}
void latency(std::vector<double>& samples, const char* name) {
    check(!samples.empty(), "missing latency samples");
    std::sort(samples.begin(), samples.end());
    std::cout << name << " count=" << samples.size();
    for (unsigned p : {50, 95, 99, 100})
        std::cout << " p" << p << "_us=" << samples[(samples.size()*p-1)/100];
    std::cout << '\n';
}
}

int main(int argc, char** argv) try {
    auto cycles = argc > 1 ? std::stoull(argv[1]) : 256;
    check(cycles >= 128 && cycles <= 10000000, "expected 128..10000000 cycles");
    Files files;
    auto model = text::parse_text("Item : Row { body = \"\" }");
    auto schema = std::make_shared<Schema>(wire::FrozenModel(model.model).view());
    Injection fault;
    auto open_pub = [&] {
        return std::make_unique<PersistentPublisher>(open_sqlite((files.dir / "publisher").string()), schema, 1, 1);
    };
    auto open_peer = [&] {
        return std::make_unique<PersistentReplica>(open_sqlite((files.dir / "replica").string(),
            [&](FaultPoint point) { fault(point); }), schema, 1);
    };
    auto pub = open_pub();
    auto peer = open_peer();
    pub->publish({Splice{"rows",0,0,{{1,"Item"}}}},1);
    transfer(*pub,*peer,fault);
    std::vector<double> plain, during;
    std::string expected;
    live::Packet latest;
    for (u64 i=1; i<=cycles; ++i) {
        if (i % 64 == 1) pub->start_checkpoint(1024);
        bool pending = pub->checkpoint_pending();
        auto begin = Clock::now();
        if (i%4) pub->advance(i+1);
        else {
            expected = std::to_string(i) + std::string(8192,'x');
            latest = pub->publish({SetField{1,"body",expected}}, i+1, std::to_string(i));
        }
        auto elapsed = std::chrono::duration<double,std::micro>(Clock::now()-begin).count();
        (pending ? during : plain).push_back(elapsed);
        if (pending) pub->step_checkpoint(1);
        if (i%64 == 0) {
            check(!pub->checkpoint_pending(), "unfinished checkpoint");
            pub->compact();
            pub->release_receipts_through(i-63);
        }
        if (i%128 == 0) {
            auto head = pub->head(), ack = peer->durable_ack();
            pub.reset();
            peer.reset();
            pub = open_pub();
            peer = open_peer();
            check(pub->head() == head && pub->watermark() == i+1 && peer->ack() == ack, "restart");
            check(pub->publish({SetField{1,"body",expected}}, i+1, std::to_string(i)) == latest &&
                  pub->head() == head && pub->stats().receipt_count == 16, "durable retry and receipt retention");
            check(pub->resume(ack,{16384,1}).reason == live::SyncReason::HistoryExpired, "expired peer");
            transfer(*pub,*peer,fault);
        } else if (i%16 == 0 && i%128 < 64) catch_up(*pub,*peer,fault);
        if (i%16 == 0 && i%128 < 64)
            check(peer->durable_ack() == pub->head() && std::get<std::string>(peer->view().get(1,"body")) == expected,
                  "reconnect contents");
    }
    if (pub->checkpoint_pending()) pub->cancel_checkpoint();
    if (pub->resume(peer->ack(),{16384,1}).reason == live::SyncReason::HistoryExpired) transfer(*pub,*peer,fault);
    else catch_up(*pub,*peer,fault);
    peer.reset();
    peer = open_peer();
    check(peer->durable_ack() == pub->head() && std::get<std::string>(peer->view().get(1,"body")) == expected, "final state");
    latency(plain,"publish_or_advance");
    latency(during,"publish_or_advance_with_frozen_view");
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
