#include "vsl/storage/persistent.hpp"
#include <sqlite3.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace vsl::storage {
namespace {
using Visitor = std::function<void(std::string_view)>;
struct ReadOnly : Transaction {
    Transaction& tx;
    explicit ReadOnly(Transaction& value) : tx(value) {}
    std::optional<Packet> get(std::string_view k) override { return tx.get(k); }
    bool empty() override { return tx.empty(); }
    u64 count(std::string_view prefix) override { return tx.count(prefix); }
    void visit_keys(std::string_view prefix, const Visitor& fn) override { tx.visit_keys(prefix, fn); }
    void put(std::string_view, std::span<const u8>) override { throw Error("read-only transaction"); }
    void erase(std::string_view) override { throw Error("read-only transaction"); }
};

struct Base : Store, std::enable_shared_from_this<Base> {
    std::mutex mutex;
    Hook hook;
    explicit Base(Hook h) : hook(std::move(h)) {}
    void signal(FaultPoint point) override { if (hook) hook(point); }
    void committed() noexcept {
        // A post-commit observer cannot turn success into a rollback.
        try { signal(FaultPoint::AfterCommit); } catch (...) {}
    }
};

using Map = std::map<std::string, Packet, std::less<>>;
struct MemoryTx : Transaction {
    Map& rows;
    Map staged, removed;
    explicit MemoryTx(Map& map) : rows(map) {}
    std::optional<Packet> get(std::string_view k) override {
        if (removed.contains(k)) return {};
        if (auto it = staged.find(k); it != staged.end()) return it->second;
        if (auto it = rows.find(k); it != rows.end()) return it->second;
        return {};
    }
    void put(std::string_view k, std::span<const u8> v) override {
        removed.erase(std::string(k));
        staged[std::string(k)] = Packet(v.begin(), v.end());
    }
    void erase(std::string_view k) override {
        staged.erase(std::string(k));
        removed.try_emplace(std::string(k));
    }
    bool empty() override {
        if (!staged.empty()) return false;
        for (const auto& row : rows) if (!removed.contains(row.first)) return false;
        return true;
    }
    u64 count(std::string_view prefix) override {
        u64 n = 0;
        for (auto i = rows.lower_bound(prefix); i != rows.end() && i->first.starts_with(prefix); ++i)
            if (!removed.contains(i->first) && !staged.contains(i->first)) ++n;
        for (auto i = staged.lower_bound(prefix); i != staged.end() && i->first.starts_with(prefix); ++i) ++n;
        return n;
    }
    void visit_keys(std::string_view prefix, const Visitor& fn) override {
        if (!prefix.ends_with('/')) throw Error("invalid storage prefix");
        for (auto i = rows.lower_bound(prefix); i != rows.end() && i->first.starts_with(prefix); ++i)
            if (!removed.contains(i->first) && !staged.contains(i->first)) fn(i->first);
        for (auto i = staged.lower_bound(prefix); i != staged.end() && i->first.starts_with(prefix); ++i)
            fn(i->first);
    }
};
struct Memory : Base {
    using Base::Base;
    Map rows;
    Durability durability() const noexcept override { return Durability::Memory; }
    void flush() override {}
    void transaction(const std::function<void(Transaction&)>& fn) override {
        auto keep_alive = shared_from_this();
        std::lock_guard lock(mutex);
        MemoryTx tx(rows);
        fn(tx);
        if (tx.staged.empty() && tx.removed.empty()) return;
        signal(FaultPoint::BeforeCommit);
        for (const auto& row : tx.removed) rows.erase(row.first);
        for (const auto& row : tx.staged) rows.erase(row.first);
        rows.merge(tx.staged);
        committed();
    }
};

struct Statement {
    sqlite3* db;
    sqlite3_stmt* stmt = nullptr;
    Statement(sqlite3* d, const char* sql) : db(d) {
        check(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr));
    }
    ~Statement() { sqlite3_finalize(stmt); }
    void check(int result) {
        if (result != SQLITE_OK) throw Error(sqlite3_errmsg(db));
    }
    void key(std::string_view k) {
        if (k.empty() || k.size() > 65536) throw Error("invalid store key");
        check(sqlite3_bind_text(stmt, 1, k.data(), static_cast<int>(k.size()), SQLITE_TRANSIENT));
    }
    void range(std::string_view prefix) {
        if (!prefix.ends_with('/')) throw Error("invalid storage prefix");
        key(prefix);
        auto upper = std::string(prefix);
        ++upper.back();
        check(sqlite3_bind_text(stmt, 2, upper.data(), static_cast<int>(upper.size()), SQLITE_TRANSIENT));
    }
    bool row() {
        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        throw Error(sqlite3_errmsg(db));
    }
};
struct SqlTx : Transaction {
    sqlite3* db;
    bool dirty = false;
    explicit SqlTx(sqlite3* d) : db(d) {}
    std::optional<Packet> get(std::string_view k) override {
        Statement st(db, "SELECT v FROM vsl_storage WHERE k=?");
        st.key(k);
        if (!st.row()) return {};
        if (sqlite3_column_type(st.stmt, 0) != SQLITE_BLOB) throw Error("expected binary storage record");
        int size = sqlite3_column_bytes(st.stmt, 0);
        if (size == 0) return Packet{};
        const auto* data = static_cast<const u8*>(sqlite3_column_blob(st.stmt, 0));
        if (!data) throw Error("cannot load storage record");
        return Packet(data, data + size);
    }
    void put(std::string_view k, std::span<const u8> v) override {
        Statement st(db, "INSERT OR REPLACE INTO vsl_storage(k,v) VALUES(?,?)");
        st.key(k);
        if (v.empty()) st.check(sqlite3_bind_zeroblob(st.stmt, 2, 0));
        else st.check(sqlite3_bind_blob64(st.stmt, 2, v.data(), v.size(), SQLITE_STATIC));
        st.row();
        dirty = true;
    }
    void erase(std::string_view k) override {
        Statement st(db, "DELETE FROM vsl_storage WHERE k=?");
        st.key(k);
        st.row();
        dirty = true;
    }
    bool empty() override { return !Statement(db, "SELECT 1 FROM vsl_storage LIMIT 1").row(); }
    u64 count(std::string_view prefix) override {
        Statement st(db, "SELECT count(*) FROM vsl_storage WHERE k >= ?1 AND k < ?2");
        st.range(prefix);
        if (!st.row()) throw Error("missing count result");
        return static_cast<u64>(sqlite3_column_int64(st.stmt, 0));
    }
    void visit_keys(std::string_view prefix, const Visitor& fn) override {
        Statement st(db, "SELECT k FROM vsl_storage WHERE k >= ?1 AND k < ?2");
        st.range(prefix);
        while (st.row()) {
            auto text = sqlite3_column_text(st.stmt, 0);
            if (!text) throw Error("cannot load storage key");
            fn({reinterpret_cast<const char*>(text), static_cast<size_t>(sqlite3_column_bytes(st.stmt, 0))});
        }
    }
};
struct Sqlite : Base {
    using Connection = std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)>;
    Connection db{nullptr, sqlite3_close_v2};
    std::string filename;
    std::mutex reader_mutex;
    Connection idle{nullptr, sqlite3_close_v2};
    static void exec(sqlite3* conn, const char* sql) {
        if (sqlite3_exec(conn, sql, nullptr, nullptr, nullptr) != SQLITE_OK) throw Error(sqlite3_errmsg(conn));
    }
    static Connection connect(const std::string& path, int flags) {
        sqlite3* raw = nullptr;
        int rc = sqlite3_open_v2(path.c_str(), &raw, flags | SQLITE_OPEN_PRIVATECACHE, nullptr);
        Connection conn(raw, sqlite3_close_v2);
        if (rc != SQLITE_OK) throw Error(raw ? sqlite3_errmsg(raw) : "SQLite open failed");
        sqlite3_limit(raw, SQLITE_LIMIT_LENGTH, static_cast<int>(live::max_frame_bytes + 65536));
        sqlite3_busy_timeout(raw, 5000);
        return conn;
    }
    Sqlite(const std::string& path, Hook hook) : Base(std::move(hook)) {
        if (path.empty() || path == ":memory:" || path.starts_with("file:") || path.find('\0') != path.npos)
            throw Error("persistent storage requires a filesystem path");
        db = connect(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        auto raw = db.get();
        auto resolved = sqlite3_db_filename(raw, "main");
        if (!resolved || !*resolved) throw Error("missing persistent database filename");
        filename = resolved;
        exec(raw, "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA fullfsync=ON;");
        {
            Statement mode(raw, "PRAGMA journal_mode");
            auto name = mode.row() ? sqlite3_column_text(mode.stmt, 0) : nullptr;
            if (!name || std::string_view(reinterpret_cast<const char*>(name)) != "wal")
                throw Error("SQLite WAL unavailable");
        }
        exec(raw, "CREATE TABLE IF NOT EXISTS vsl_storage(k TEXT PRIMARY KEY, v BLOB NOT NULL)");
    }
    ~Sqlite() override {
        idle.reset();
        if (db) {
            sqlite3_wal_checkpoint_v2(db.get(), "main", SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
            db.reset();
        }
    }
    Durability durability() const noexcept override { return Durability::Durable; }
    void flush() override {
        std::lock_guard lock(mutex);
        int rc = sqlite3_wal_checkpoint_v2(db.get(), "main", SQLITE_CHECKPOINT_FULL, nullptr, nullptr);
        if (rc != SQLITE_OK) throw Error(sqlite3_errmsg(db.get()));
    }
    void transaction(const std::function<void(Transaction&)>& fn) override {
        auto keep_alive = shared_from_this();
        std::lock_guard lock(mutex);
        exec(db.get(), "BEGIN IMMEDIATE");
        SqlTx tx(db.get());
        try {
            fn(tx);
            if (tx.dirty) signal(FaultPoint::BeforeCommit);
            exec(db.get(), "COMMIT");
        } catch (...) {
            sqlite3_exec(db.get(), "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
        if (tx.dirty) committed();
    }
    void read_transaction(const std::function<void(Transaction&)>& fn) override {
        auto keep_alive = shared_from_this();
        Connection conn(nullptr, sqlite3_close_v2);
        {
            std::lock_guard lock(reader_mutex);
            conn = std::move(idle);
        }
        if (!conn) conn = connect(filename, SQLITE_OPEN_READONLY);
        exec(conn.get(), "BEGIN");
        SqlTx tx(conn.get());
        ReadOnly view(tx);
        fn(view);
        exec(conn.get(), "COMMIT");
        // Discard failed connections by closing them, which also rolls back the snapshot.
        std::lock_guard lock(reader_mutex);
        if (!idle) idle = std::move(conn);
    }
};
}
void Store::read_transaction(const std::function<void(Transaction&)>& fn) {
    transaction([&](Transaction& tx) {
        ReadOnly view(tx);
        fn(view);
    });
}
Backend open_memory(Hook h) { return std::make_shared<Memory>(std::move(h)); }
Backend open_sqlite(std::string path, Hook h) { return std::make_shared<Sqlite>(path, std::move(h)); }
}
