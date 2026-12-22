#include <vsl/window/cache.hpp>
#include <vsl/model/xxh3.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace vsl::window {
namespace {
using Int = sqlite3_int64;
constexpr Number block_size = 64 * 1024;
constexpr int page_kind = 0, text_kind = 1;

Int bits(Number value) { return std::bit_cast<Int>(value); }

void check(sqlite3* db, int result) {
    if (result != SQLITE_OK) throw std::runtime_error(db ? sqlite3_errmsg(db) : sqlite3_errstr(result));
}

void exec(sqlite3* db, const char* sql) {
    check(db, sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
}

struct Transaction {
    sqlite3* db;
    explicit Transaction(sqlite3* d) : db(d) { exec(db, "BEGIN IMMEDIATE"); }
    ~Transaction() { if (db) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr); }
    void commit() { exec(db, "COMMIT"); db = nullptr; }
};

class Statement {
    sqlite3* db_;
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt_{nullptr, sqlite3_finalize};
    void bind(int i, Int n) { check(db_, sqlite3_bind_int64(stmt_.get(), i, n)); }
    void bind(int i, std::string_view s) {
        check(db_, sqlite3_bind_blob64(stmt_.get(), i, s.data(), s.size(), SQLITE_TRANSIENT));
    }
public:
    template<class... Args>
    Statement(sqlite3* db, const char* sql, const Args&... args) : db_(db) {
        sqlite3_stmt* stmt = nullptr;
        check(db, sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr));
        stmt_.reset(stmt);
        set(args...);
    }
    template<class... Args> void set(const Args&... args) {
        check(db_, sqlite3_reset(stmt_.get()));
        int i = 0;
        (bind(++i, args), ...);
    }
    bool next() {
        int result = sqlite3_step(stmt_.get());
        if (result == SQLITE_ROW) return true;
        if (result != SQLITE_DONE) check(db_, result);
        return false;
    }
    Int num(int i) const { return sqlite3_column_int64(stmt_.get(), i); }
    std::string_view bytes(int i) const {
        auto p = static_cast<const char*>(sqlite3_column_blob(stmt_.get(), i));
        return p ? std::string_view(p, sqlite3_column_bytes(stmt_.get(), i)) : std::string_view{};
    }
};

void append(std::string& s, Number n) {
    for (unsigned i = 0; i < 8; ++i) s += static_cast<char>(n >> (8 * i));
}

std::string scope_key(const CacheScope& scope, Identity id) {
    std::string key;
    for (const auto* part : {&scope.host, &scope.user, &scope.subscription}) {
        if (part->empty() || part->size() > 4096) throw std::invalid_argument("invalid cache scope");
        append(key, part->size());
        key += *part;
    }
    for (auto n : {scope.permission_version, id.collection, id.epoch, id.ordering, id.scope, id.baseline})
        append(key, n);
    return key;
}

struct Entry {
    int kind;
    Int slot;
    Number revision, source, tail, size;
    Int block_seed(std::string_view key) const {
        if (kind == text_kind && tail) return Entry{kind,slot,source,0,0,tail}.checksum(key);
        return checksum(key);
    }
    Int checksum(std::string_view key) const {
        std::string data(key);
        for (Number n : {Number(kind), Number(slot), revision, source, tail, size}) append(data, n);
        return bits(xxh3_64(data));
    }
};

Int digest_tag(Int seed, Number hash) {
    std::string data;
    append(data, hash);
    return bits(xxh3_64(data, Number(seed)));
}

template<class Visit>
bool fetch_blocks(sqlite3* db, Int row, Number size, Int seed, Number start, Number count, Visit visit) {
    if (!count) return true;
    const Number end = start + count;
    Statement q(db, "SELECT idx,data,checksum FROM vsl_wc1_block WHERE entry=? AND idx>=? AND idx<? ORDER BY idx",
                row, bits(start / block_size), bits((end + block_size - 1) / block_size));
    for (Number off = start - start % block_size; off < end; off += block_size) {
        if (!q.next() || Number(q.num(0)) != off / block_size) return false;
        const auto data = q.bytes(1);
        if (data.size() != std::min(block_size, size - off) ||
            bits(xxh3_64(data, Number(seed) ^ off)) != q.num(2)) return false;
        const auto begin = std::max(off, start);
        visit(data.substr(static_cast<size_t>(begin - off), static_cast<size_t>(std::min(off + block_size, end) - begin)));
    }
    return true;
}

struct Snapshot final : blob::Source {
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db{nullptr, sqlite3_close};
    mutable std::mutex mutex;
    Int row = 0, seed = 0;
    Number size = 0;

    explicit Snapshot(const char* path) {
        if (!path || !*path) throw std::runtime_error("cache reader requires a file");
        sqlite3* raw = nullptr;
        const int rc = sqlite3_open_v2(path, &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_PRIVATECACHE, nullptr);
        db.reset(raw);
        check(raw, rc);
        check(raw, sqlite3_busy_timeout(raw, 3000));
        sqlite3_limit(raw, SQLITE_LIMIT_LENGTH, 128 * 1024);
        exec(raw, "PRAGMA cache_size=-256; BEGIN");
        Statement mode(raw, "PRAGMA journal_mode");
        if (!mode.next() || mode.bytes(0) != "wal") throw std::runtime_error("cache reader requires WAL");
    }

    void read_at(Number offset, std::span<std::uint8_t> out) const override {
        if (offset > size || out.size() > size - offset) throw std::out_of_range("cache blob range");
        std::lock_guard lock(mutex);
        if (!fetch_blocks(db.get(), row, size, seed, offset, out.size(), [&](std::string_view part) {
            std::memcpy(out.data(), part.data(), part.size());
            out = out.subspan(part.size());
        })) throw std::runtime_error("missing or damaged cache block");
    }
};
} // namespace

struct Cache::Impl {
    const std::string key;
    const Identity identity;
    const CacheBudget budget;
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection{nullptr, sqlite3_close};
    sqlite3* db = nullptr;
    std::string db_filename;
    mutable std::mutex wal_mutex;
    mutable bool wal_ready = false;

    static CacheBudget sanitize_budget(CacheBudget b) noexcept {
        constexpr Number max_signed = Number(std::numeric_limits<Int>::max());
        if (b.bytes > max_signed) b.bytes = max_signed;
        return b;
    }

    Impl(const std::filesystem::path& file, const CacheScope& scope, Identity id, CacheBudget limits)
        : key(scope_key(scope, id)), identity(id), budget(sanitize_budget(limits)) {
        const auto path = file.u8string();
        if (path.empty() || path.find(u8'\0') != path.npos) throw std::invalid_argument("invalid cache path");
        int result = sqlite3_open_v2(reinterpret_cast<const char*>(path.c_str()), &db,
                                     SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_PRIVATECACHE, nullptr);
        connection.reset(db);
        check(db, result);
        check(db, sqlite3_busy_timeout(db, 3000));
        exec(db, "PRAGMA foreign_keys=ON");
        if (const char* fn = sqlite3_db_filename(db, "main"); fn && *fn) db_filename = fn;
        Transaction tx(db);
        exec(db, R"sql(
            CREATE TABLE IF NOT EXISTS vsl_wc1_entry(
                id INTEGER PRIMARY KEY, ns BLOB NOT NULL, kind INTEGER NOT NULL, slot INTEGER NOT NULL,
                rev INTEGER NOT NULL, source INTEGER NOT NULL, tail INTEGER NOT NULL,
                size INTEGER NOT NULL CHECK(size>=0), checksum INTEGER NOT NULL,
                focus INTEGER NOT NULL, stamp INTEGER NOT NULL, UNIQUE(ns,kind,slot));
            CREATE INDEX IF NOT EXISTS vsl_wc1_lru ON vsl_wc1_entry(ns,stamp);
            CREATE TABLE IF NOT EXISTS vsl_wc1_block(
                entry INTEGER NOT NULL REFERENCES vsl_wc1_entry ON DELETE CASCADE,
                idx INTEGER NOT NULL, data BLOB NOT NULL CHECK(length(data) BETWEEN 1 AND 65536),
                checksum INTEGER NOT NULL, PRIMARY KEY(entry,idx)) WITHOUT ROWID;
            CREATE TABLE IF NOT EXISTS vsl_wc1_digest(
                entry INTEGER PRIMARY KEY REFERENCES vsl_wc1_entry ON DELETE CASCADE,
                hash INTEGER NOT NULL, checksum INTEGER NOT NULL);
        )sql");
        trim();
        tx.commit();
    }

    CacheUsage usage() const {
        Statement q(db, "SELECT coalesce(sum(size),0),count(*) FROM vsl_wc1_entry WHERE ns=?", key);
        q.next();
        return {Number(q.num(0)), Number(q.num(1))};
    }

    Int clock() const {
        Statement q(db, "SELECT coalesce(max(stamp),0)+1 FROM vsl_wc1_entry WHERE ns=?", key);
        q.next();
        return q.num(0);
    }

    void drop(Int id) { Statement(db, "DELETE FROM vsl_wc1_entry WHERE id=?", id).next(); }
    void unfocus() { Statement(db, "UPDATE vsl_wc1_entry SET focus=0 WHERE ns=? AND focus=1", key).next(); }

    bool trim(Int incoming = 0) {
        auto used = usage();
        while (used.bytes > budget.bytes || used.entries > budget.entries) {
            std::array<Int, 64> victims;
            size_t n = 0;
            {
                Statement q(db, R"sql(
                    SELECT id,size FROM vsl_wc1_entry WHERE ns=?1
                    ORDER BY focus, CASE WHEN kind=0 AND abs(slot-(SELECT slot FROM vsl_wc1_entry
                        WHERE ns=?1 AND focus=1))<=?2 THEN 1 ELSE 0 END, stamp LIMIT ?3
                )sql", key, budget.neighbors, Int(victims.size()));
                while (q.next()) {
                    if (q.num(0) == incoming) return false;
                    victims[n++] = q.num(0);
                    used.bytes -= Number(q.num(1));
                    --used.entries;
                    if (used.bytes <= budget.bytes && used.entries <= budget.entries) break;
                }
            }
            if (!n) throw std::runtime_error("invalid cache accounting");
            for (size_t i = 0; i < n; ++i) drop(victims[i]);
        }
        return true;
    }

    bool save(const Entry& e, bool focus, const TextSource& read, std::optional<Number> expected = {}) {
        if (!budget.entries || e.size > budget.bytes || e.size > Number(std::numeric_limits<Int>::max())) return false;
        Transaction tx(db);
        if (e.kind == page_kind) {
            Statement q(db, "SELECT rev,source,tail,slot,focus FROM vsl_wc1_entry WHERE ns=? AND kind=0 ORDER BY focus DESC LIMIT 1", key);
            if (q.next()) {
                const Number rev = q.num(0), source = q.num(1);
                if (rev > e.revision || source > e.source) return false;
                if (rev != e.revision) {
                    if (!focus) return false;
                    Statement(db, "DELETE FROM vsl_wc1_entry WHERE ns=? AND kind=0", key).next();
                } else {
                    if (source != e.source || Number(q.num(2)) != e.tail) return false;
                    focus = focus || !q.num(4) || q.num(3) == e.slot;
                }
            } else focus = true;
        } else {
            Statement q(db, "SELECT rev FROM vsl_wc1_entry WHERE ns=? AND kind=1 AND slot=?", key, e.slot);
            if (q.next() && Number(q.num(0)) > e.revision) return false;
        }
        if (focus) unfocus();
        const Int seed = e.checksum(key);
        Statement(db, "INSERT OR REPLACE INTO vsl_wc1_entry(ns,kind,slot,rev,source,tail,size,checksum,focus,stamp)"
                      " VALUES(?,?,?,?,?,?,?,?,?,?)", key, e.kind, e.slot, bits(e.revision), bits(e.source),
                  bits(e.tail), bits(e.size), seed, focus, clock()).next();
        Int row = sqlite3_last_insert_rowid(db);
        if (!trim(row)) return false;
        Statement chunk(db, "INSERT INTO vsl_wc1_block VALUES(?,?,?,?)");
        std::string buf;
        Number hash = blob::seed;
        for (Number off = 0; off < e.size; off += block_size) {
            buf.resize(static_cast<size_t>(std::min(block_size, e.size - off)));
            if (!read(off, std::span<char>(buf))) return false;
            if (e.kind == text_kind) hash = blob::hash(blob::bytes(buf), hash);
            chunk.set(row, bits(off / block_size), buf, bits(xxh3_64(buf, Number(seed) ^ off)));
            chunk.next();
        }
        if (expected && *expected != hash) return false;
        if (e.kind == text_kind)
            Statement(db, "INSERT INTO vsl_wc1_digest VALUES(?,?,?)", row, bits(hash), digest_tag(seed, hash)).next();
        tx.commit();
        return true;
    }

    std::optional<std::string> fetch(Int row, const Entry& e, Number start, Number count) {
        std::string result;
        if (!fetch_blocks(db, row, e.size, e.block_seed(key), start, count,
                          [&](std::string_view part) { result.append(part); })) return {};
        return result;
    }

    std::optional<Page> page(std::optional<std::int32_t> slot, bool focus) {
        Transaction tx(db);
        Statement q(db, "SELECT id,slot,rev,source,tail,size,checksum FROM vsl_wc1_entry WHERE ns=? AND kind=0"
                        " AND ((? AND focus=1) OR (? AND slot=?))", key, !slot, slot.has_value(), slot.value_or(0));
        if (!q.next()) return {};
        const Int row = q.num(0);
        Entry e{page_kind, q.num(1), Number(q.num(2)), Number(q.num(3)), Number(q.num(4)), Number(q.num(5))};
        std::optional<Page> p;
        if (e.checksum(key) == q.num(6) && e.size <= max_packet_bytes && e.size <= budget.bytes) {
            if (auto data = fetch(row, e, 0, e.size)) {
                try {
                    p = decode({reinterpret_cast<const std::uint8_t*>(data->data()), data->size()});
                } catch (const std::logic_error&) {
                    // A packet rejected by the window codec is a cache miss.
                }
            }
        }
        if (!p || p->kind != Kind::Snapshot || p->position() != Subscription{identity, e.revision, e.source, e.tail}) {
            drop(row);
            p.reset();
        } else {
            if (focus) unfocus();
            Statement(db, "UPDATE vsl_wc1_entry SET stamp=?,focus=max(focus,?) WHERE id=?", clock(), focus, row).next();
        }
        tx.commit();
        return p;
    }
};

Cache::Cache(const std::filesystem::path& path, const CacheScope& scope, Identity id, CacheBudget budget)
    : impl_(std::make_unique<Impl>(path, scope, id, budget)) {}
Cache::~Cache() = default;

bool Cache::store(std::int32_t slot, const Page& page, bool focus) {
    if (page.identity != impl_->identity || page.kind != Kind::Snapshot) return false;
    const auto packet = encode(page);
    return impl_->save({page_kind, slot, page.revision, page.source, page.tail, packet->size()}, focus,
        [&](Number off, std::span<char> out) {
            std::memcpy(out.data(), packet->data() + off, out.size());
            return true;
        });
}

std::optional<Page> Cache::latest() { return impl_->page({}, false); }
std::optional<Page> Cache::load(std::int32_t slot, bool focus) { return impl_->page(slot, focus); }

bool Cache::store_text(Number id, Number revision, std::string_view bytes) {
    return store_text(id, revision, bytes.size(), [&](Number off, std::span<char> out) {
        std::memcpy(out.data(), bytes.data() + off, out.size());
        return true;
    });
}

bool Cache::store_text(Number id, Number revision, Number size, const TextSource& read) {
    return impl_->save({text_kind, bits(id), revision, 0, 0, size}, false, read);
}

bool Cache::store_blob(Number id, Number revision, const blob::Reader& reader) {
    return impl_->save({text_kind, bits(id), revision, 0, 0, reader.size()}, false,
        [&](Number off, std::span<char> out) {
            reader.read_at(off, {reinterpret_cast<std::uint8_t*>(out.data()), out.size()});
            return true;
        }, reader.ref().hash);
}

bool Cache::append_blob(blob::BlobRef base, const blob::Reader& updated) {
    auto& c = *impl_;
    auto target = updated.ref();
    if (!base.size || base.id != target.id || base.revision >= target.revision || base.size >= target.size ||
        target.size > c.budget.bytes || target.size > Number(std::numeric_limits<Int>::max())) return false;
    Transaction tx(c.db);
    Entry e{text_kind,bits(base.id),base.revision,0,0,base.size};
    Int row;
    {
        Statement q(c.db,"SELECT e.id,e.source,e.tail,e.checksum,d.hash,d.checksum FROM vsl_wc1_entry e "
            "JOIN vsl_wc1_digest d ON d.entry=e.id WHERE e.ns=? AND e.kind=1 AND e.slot=? AND e.rev=? AND e.size=?",
            c.key,e.slot,bits(base.revision),bits(base.size));
        if (!q.next()) return false;
        row = q.num(0);
        e.source = Number(q.num(1)); e.tail = Number(q.num(2));
        if (q.num(3)!=e.checksum(c.key) || Number(q.num(4))!=base.hash ||
            q.num(5)!=digest_tag(q.num(3),base.hash)) return false;
    }
    auto seed = e.block_seed(c.key);
    Number first = base.size-base.size%block_size;
    auto buf = c.fetch(row,e,first,base.size-first);
    if (!buf) return false;
    Number hash = base.hash;
    Statement chunk(c.db,"INSERT OR REPLACE INTO vsl_wc1_block VALUES(?,?,?,?)");
    for (Number off = first; off < target.size; off += block_size) {
        auto skip = buf->size();
        buf->resize(static_cast<size_t>(std::min(block_size,target.size-off)));
        std::span<std::uint8_t> bytes(reinterpret_cast<std::uint8_t*>(buf->data()+skip),buf->size()-skip);
        updated.read_at(off+skip,bytes);
        hash = blob::hash(bytes,hash);
        chunk.set(row,bits(off/block_size),*buf,bits(xxh3_64(*buf,Number(seed)^off)));
        chunk.next();
        buf->clear();
    }
    if (hash != target.hash) return false;
    if (!e.tail) { e.source = base.revision; e.tail = base.size; }
    e.revision = target.revision; e.size = target.size;
    Statement(c.db,"UPDATE vsl_wc1_entry SET source=?,tail=?,rev=?,size=?,checksum=?,stamp=? WHERE id=?",
              bits(e.source),bits(e.tail),bits(e.revision),bits(e.size),e.checksum(c.key),c.clock(),row).next();
    Statement(c.db,"UPDATE vsl_wc1_digest SET hash=?,checksum=? WHERE entry=?",
              bits(hash),digest_tag(e.checksum(c.key),hash),row).next();
    if (!c.trim(row)) return false;
    tx.commit();
    return true;
}

std::optional<blob::Reader> Cache::open_blob(Number id, Number revision) const {
    const auto& c = *impl_;
    {
        std::lock_guard lock(c.wal_mutex);
        if (!c.wal_ready) {
            exec(c.db, "PRAGMA journal_mode=WAL; SELECT 1 FROM vsl_wc1_entry LIMIT 1");
            c.wal_ready = true;
        }
    }
    auto snapshot = std::make_shared<Snapshot>(c.db_filename.c_str());
    Statement q(snapshot->db.get(), "SELECT e.id,e.size,e.checksum,d.hash,d.checksum,e.source,e.tail FROM vsl_wc1_entry e "
                "JOIN vsl_wc1_digest d ON e.id=d.entry WHERE e.ns=? AND e.kind=1 AND e.slot=? AND e.rev=?",
                c.key, bits(id), bits(revision));
    if (!q.next() || q.num(1) < 0 || Number(q.num(1)) > c.budget.bytes) return {};
    snapshot->row = q.num(0);
    snapshot->size = Number(q.num(1));
    const Entry e{text_kind, bits(id), revision, Number(q.num(5)), Number(q.num(6)), snapshot->size};
    snapshot->seed = e.block_seed(c.key);
    const Number hash = Number(q.num(3));
    if (q.num(2) != e.checksum(c.key) || q.num(4) != digest_tag(q.num(2), hash)) return {};
    return blob::Reader({id, revision, snapshot->size, hash}, snapshot);
}

std::optional<std::string> Cache::read_text(Number id, Number revision, Number offset, Number count) {
    auto& c = *impl_;
    Transaction tx(c.db);
    Statement q(c.db, "SELECT id,rev,size,checksum,source,tail FROM vsl_wc1_entry WHERE ns=? AND kind=1 AND slot=?", c.key, bits(id));
    if (!q.next()) return {};
    const Int row = q.num(0);
    Entry e{text_kind, bits(id), Number(q.num(1)), Number(q.num(4)), Number(q.num(5)), Number(q.num(2))};
    std::optional<std::string> result;
    if (e.checksum(c.key) == q.num(3) && e.size <= c.budget.bytes) {
        if (e.revision != revision || offset > e.size || count > e.size - offset) return {};
        result = c.fetch(row, e, offset, count);
    }
    if (result) Statement(c.db, "UPDATE vsl_wc1_entry SET stamp=? WHERE id=?", c.clock(), row).next();
    else c.drop(row);
    tx.commit();
    return result;
}

CacheUsage Cache::usage() const { return impl_->usage(); }
void Cache::clear() { Statement(impl_->db, "DELETE FROM vsl_wc1_entry WHERE ns=?", impl_->key).next(); }

} // namespace vsl::window
