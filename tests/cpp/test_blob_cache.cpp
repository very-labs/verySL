#include <vsl/blob/blob.hpp>
#include <vsl/window/cache.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <random>
#include <span>
#include <stdexcept>
#include <string>

namespace {
using namespace vsl::window;
namespace blob = vsl::blob;
namespace fs = std::filesystem;
constexpr Identity identity{11, 22, 33, 44, 55};
const CacheScope scope{"host", "user", "posts", 7};
constexpr Number block = 65536, length = 32 * block + 3;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Pattern final : blob::Source {
    mutable Number calls = 0;
    void read_at(Number offset, std::span<std::uint8_t> out) const override {
        check(offset % block == 0 && out.size() == std::min(block, length - offset), "bounded import");
        ++calls;
        std::fill(out.begin(), out.end(), static_cast<std::uint8_t>('A' + offset / block));
    }
};

Number expected_hash() {
    Number hash = blob::seed;
    for (Number off = 0; off < length; off += block) {
        const std::string part(static_cast<size_t>(std::min(block, length - off)), char('A' + off / block));
        hash = blob::hash(blob::bytes(part), hash);
    }
    return hash;
}

void damage(const fs::path& file, const char* sql) {
    sqlite3* raw = nullptr;
    const auto path = file.u8string();
    auto rc = sqlite3_open(reinterpret_cast<const char*>(path.c_str()), &raw);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    check(rc == SQLITE_OK && sqlite3_exec(raw, sql, nullptr, nullptr, nullptr) == SQLITE_OK &&
          sqlite3_changes(raw) == 1, "damage fixture");
}

void snapshots(const fs::path& file) {
    const auto pattern = std::make_shared<Pattern>();
    const auto hash = expected_hash();
    blob::Reader input({1, 1, length, hash}, pattern);
    {
        Cache small(file, scope, identity, {length - 1, 1, 0});
        check(!small.store_blob(9, 5, input) && !pattern->calls, "reject oversize before import");
    }
    {
        Cache c(file, scope, identity);
        check(c.store_blob(9, 5, input) && pattern->calls == 33, "streamed insert");
        check(c.read_text(9, 5, block - 1, 2) == "AB", "existing API reads imported bytes");
        check(!c.store_blob(9, 6, blob::Reader({1, 2, length, hash ^ 1}, pattern)), "bad input digest");
    }
    blob::Reader saved;
    {
        Cache c(file, scope, identity, {length, 1, 0});
        auto r = c.open_blob(9, 5);
        check(r && r->ref() == blob::BlobRef{9, 5, length, hash}, "restart and rollback");
        check(!r->try_view(0, 1) && r->read(block - 2, 5) == "AABBB", "copy across blocks");
        check(!c.open_blob(9, 6) && !c.open_blob(8, 5), "version isolation");
        Cache other(file, {"host", "user", "posts", 8}, identity);
        check(!other.open_blob(9, 5), "permission isolation");
        check(c.store_blob(9, 6, *r) && !c.open_blob(9, 5), "import from active snapshot");
        check(c.store_text(9, 7, "new"), "replace under reader");
        auto newer = c.open_blob(9, 7);
        check(newer && newer->read(0, 3) == "new", "new snapshot sees replacement");
        check(c.store_text(UINT64_MAX, UINT64_MAX, "") && !c.open_blob(9, 7), "evict under reader");
        auto empty = c.open_blob(UINT64_MAX, UINT64_MAX);
        check(empty && empty->verify() && empty->read(0, 0).empty(), "empty full-width version");
        c.clear();
        check(newer && newer->read(0, 3) == "new" && !c.usage().entries, "stable after clear");
        saved = *r;
    }
    check(saved.read(block - 2, 5) == "AABBB" && saved.verify(), "snapshot outlives writer");
    std::array<std::uint8_t, 2> out{};
    try {
        saved.read_at(length - 1, out);
        check(false, "out of bounds");
    } catch (const std::out_of_range&) {}
}

void lazy_validation(const fs::path& file) {
    Cache c(file, scope, identity);
    check(c.store_text(9, 5, std::string(3 * block, 'k')), "seed corruption test");
    damage(file, "UPDATE vsl_wc1_block SET data=zeroblob(length(data)) WHERE idx=2");
    auto r = c.open_blob(9, 5);
    check(r && r->read(0, 8) == "kkkkkkkk", "unread damage does not block prefix");
    bool failed = false;
    try { (void)r->read(2 * block - 1, 2); }
    catch (const std::runtime_error&) { failed = true; }
    check(failed, "reject damaged range");
    damage(file, "UPDATE vsl_wc1_digest SET checksum=checksum+1");
    check(!c.open_blob(9, 5), "digest metadata validation");
    damage(file, "DELETE FROM vsl_wc1_digest");
    check(!c.open_blob(9, 5) && c.read_text(9, 5, 0, 1) == "k", "legacy path without digest");
    c.clear();
}

void uncommitted(const fs::path& file) {
    Cache writer(file, scope, identity), reader(file, scope, identity);
    check(writer.store_text(1, 1, "before") && reader.open_blob(1, 1), "enable snapshots");
    blob::Reader previous;
    check(writer.store_text(1, 2, 5, [&](Number, std::span<char> out) {
        auto old = reader.open_blob(1, 1);
        check(old && old->materialize() == "before" && !reader.open_blob(1, 2), "isolate uncommitted writes");
        previous = *old;
        std::fill(out.begin(), out.end(), 'b');
        return true;
    }), "commit while snapshot open");
    auto current = reader.open_blob(1, 2);
    check(previous.materialize() == "before" && current && current->materialize() == "bbbbb", "both snapshots valid");
}
} // namespace

int main() try {
    auto dir = fs::temp_directory_path() / ("vsl-blob-cache-" + std::to_string(std::random_device{}()));
    check(fs::create_directory(dir), "create cache fixture");
    const auto file = dir / u8"\u7a97\u53e3.sqlite";
    snapshots(file);
    lazy_validation(file);
    uncommitted(file);
    fs::remove(file);
    fs::remove(dir / u8"\u7a97\u53e3.sqlite-wal");
    fs::remove(dir / u8"\u7a97\u53e3.sqlite-shm");
    fs::remove(dir);
    std::cout << "SQLite blob cache passed\n";
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
