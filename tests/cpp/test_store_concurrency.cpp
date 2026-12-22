#include "vsl/storage/persistent.hpp"
#include <chrono>
#include <exception>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace {
using namespace vsl::storage;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Database {
    fs::path directory = fs::temp_directory_path() / ("vsl-store-" + std::to_string(std::random_device{}()));
    fs::path file = directory / "store.db";
    Database() { check(fs::create_directory(directory), "temporary directory unavailable"); }
    std::string path() const {
        auto text = file.u8string();
        return {reinterpret_cast<const char*>(text.data()), text.size()};
    }
    ~Database() {
        std::error_code ec;
        for (auto suffix : {"-shm", "-wal", "-journal", ""}) {
            auto target = file;
            target += suffix;
            fs::remove(target, ec);
        }
        fs::remove(directory, ec);
    }
};

void contract(Backend store) {
    store->transaction([](Transaction& tx) {
        tx.put("k/one", Packet{1});
        tx.put("k/two", Packet{2});
        tx.put("ka/other", Packet{3});
    });
    store->transaction([](Transaction& tx) {
        tx.erase("k/two");
        tx.put("k/one", Packet{4});
        tx.put("k/three", Packet{5});
        int seen = 0;
        tx.visit_keys("k/", [&](std::string_view k) {
            if (k == "k/one" && tx.get(k) == Packet{4}) seen += 1;
            else if (k == "k/three" && tx.get(k) == Packet{5}) seen += 10;
            else throw std::runtime_error("wrong key in transaction");
        });
        check(seen == 11, "missing or repeated keys");
    });
    store->read_transaction([](Transaction& tx) {
        int rejected = 0;
        try { tx.put("k/one", Packet{9}); } catch (const Error&) { ++rejected; }
        try { tx.erase("k/one"); } catch (const Error&) { ++rejected; }
        check(rejected == 2, "read transaction accepted writes");
        check(!tx.empty() && tx.count("k/") == 2 && tx.get("k/one") == Packet{4}, "read transaction state");
    });
    struct Cancel {};
    bool cancelled = false;
    try {
        store->read_transaction([](Transaction& tx) {
            tx.visit_keys("k/", [](std::string_view) { throw Cancel{}; });
        });
    } catch (const Cancel&) { cancelled = true; }
    check(cancelled, "enumeration did not propagate cancellation");
    store->read_transaction([](Transaction& tx) { check(tx.get("k/one") == Packet{4}, "failed read recovery"); });
}

void parallel(const Backend& db) {
    std::future<void> task;
    auto expect_progress = [&] {
        check(task.wait_for(5s) == std::future_status::ready, "operation blocked by another transaction");
        task.get();
    };
    db->transaction([&](Transaction& writer) {
        writer.put("k/one", Packet{6});
        task = std::async(std::launch::async, [db] {
            db->read_transaction([](Transaction& reader) {
                check(reader.get("k/one") == Packet{4}, "read uncommitted change");
            });
        });
        expect_progress();
    });
    db->read_transaction([&](Transaction& reader) {
        check(reader.get("k/one") == Packet{6}, "missing committed change");
        task = std::async(std::launch::async, [db] {
            db->transaction([](Transaction& writer) { writer.put("k/one", Packet{7}); });
            db->read_transaction([](Transaction& other) {
                check(other.get("k/one") == Packet{7}, "second reader reused old snapshot");
            });
        });
        expect_progress();
        check(reader.get("k/one") == Packet{6}, "reader lost snapshot");
    });
    db->flush();
}
}

int main() try {
    contract(open_memory());
    Database file;
    int commits = 0;
    auto db = open_sqlite(file.path(), [&](FaultPoint p) { if (p == FaultPoint::AfterCommit) ++commits; });
    contract(db);
    parallel(db);
    check(commits == 4, "incorrect commit hook count");
    std::weak_ptr<Store> lifetime = db;
    db->read_transaction([&](Transaction& tx) {
        db.reset();
        check(!lifetime.expired() && tx.get("k/one") == Packet{7}, "store expired in callback");
    });
    check(lifetime.expired(), "reader retained store");
    open_sqlite(file.path())->read_transaction([](Transaction& tx) {
        check(tx.get("k/one") == Packet{7}, "reopened store lost data");
    });
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
