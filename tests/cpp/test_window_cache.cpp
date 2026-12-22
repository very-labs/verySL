#include <vsl/window/cache.hpp>
#include <sqlite3.h>

#include <algorithm>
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
namespace fs = std::filesystem;
constexpr Identity id{1, 2, 3, 4, 5};
const CacheScope scope{"test host", "reader", "posts", 7};

void check(bool ok, const char* description) {
    if (!ok) throw std::runtime_error(description);
}

void damage(const fs::path& path, const char* query) {
    sqlite3* handle = nullptr;
    auto name = path.u8string();
    auto rc = sqlite3_open(reinterpret_cast<const char*>(name.c_str()), &handle);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(handle, sqlite3_close);
    check(rc == SQLITE_OK && sqlite3_exec(handle, query, nullptr, nullptr, nullptr) == SQLITE_OK &&
          sqlite3_changes(handle) == 1, "corruption fixture");
}

void restart(const fs::path& path, Timeline& t) {
    const auto tail = t.latest(5), older = t.before(tail.before(), 5);
    {
        Cache c(path, scope, id);
        check(!c.latest() && c.store(0, tail) && c.store(-1, older, false), "cache initial window");
    }
    t.append(31, 31, "offline append", 31);
    Cache c(path, scope, id);
    auto offline = c.latest();
    check(offline == tail && c.load(-1) == older, "offline restart and arbitrary page lookup");
    Window w(id);
    check(w.merge(*offline) == Status::Applied, "restore viewport");
    auto batch = t.resume(t.follow_tail(*offline), 4096, 8);
    check(batch.status == Status::Applied && batch.packets.size() == 1, "resume after restart");
    auto delta = decode(*batch.packets.front());
    check(!c.store(0, delta) && w.merge(delta) == Status::Applied && w.find(31), "merge delta, cache snapshots only");
    t.expire_before(31);
    check(t.resume(offline->position(), 4096, 8).status == Status::Expired, "expired history requires refresh");
    auto fresh = t.latest(5);
    check(!c.store(-1, fresh, false) && c.latest() == tail, "prefetch cannot advance viewport");
    check(c.store(0, fresh) && !c.load(-1) && !c.store(0, tail) && c.latest() == fresh, "replace generation atomically");
    auto other = fresh;
    ++other.identity.epoch;
    check(!c.store(0, other) && !Cache(path, scope, other.identity).latest(), "epoch isolation");
    for (auto s : {CacheScope{"other", "reader", "posts", 7}, CacheScope{"test host", "other", "posts", 7},
                   CacheScope{"test host", "reader", "other", 7}, CacheScope{"test host", "reader", "posts", 8},
                   CacheScope{"test", " hostreader", "posts", 7}}) {
        Cache isolated(path, s, id);
        check(!isolated.latest() && isolated.store(0, tail), "separate namespaces");
        isolated.clear();
    }
    check(c.latest() == fresh, "isolated purge");
    damage(path, "UPDATE vsl_wc1_block SET data=zeroblob(length(data)) WHERE idx=0");
    check(!c.latest() && !c.usage().entries, "damaged page discarded");
}

void budgets(const fs::path& path, const Timeline& t) {
    auto p = t.latest(4), near = t.before(p.before(), 4), far = t.before(near.before(), 4);
    {
        Cache c(path, scope, id, {4096, 3, 1});
        check(c.store(0, p) && c.store(-1, near, false) && c.store(-2, far, false), "fill page budget");
        check(c.store(-3, t.before(far.before(), 4), false) && !c.load(-2) && c.load(-1) == near,
              "keep neighbors before distant pages");
        check(c.load(-1, true) == near && c.latest() == near && c.usage().entries == 3, "focus change");
        check(!c.store_text(9, 1, std::string(4096, 'x')) && c.usage().entries == 3, "reject eviction of viewport atomically");
    }
    auto bytes = encode(near)->size();
    Cache c(path, scope, id, {bytes, 3, 1});
    check(c.latest() == near && c.usage().entries == 1 && c.usage().bytes == bytes, "shrink budget on reopen");
    check(!c.store_text(1, 1, std::string(bytes + 1, 'x')) && c.latest() == near, "oversized input");
    Cache disabled(path, scope, id, {0, 0, 0});
    check(!disabled.latest() && !disabled.store(0, p) && !disabled.store_text(1, 1, ""), "zero entries");
    Cache lru(path, scope, id, {32, 2, 0});
    check(lru.store_text(1, 1, "one") && lru.store_text(2, 1, "two") && lru.read_text(1, 1, 0, 3) == "one" &&
          lru.store_text(3, 1, "three") && !lru.read_text(2, 1, 0, 3) && lru.usage().bytes == 8, "LRU touch");
    lru.clear();
}

void large_text(const fs::path& path) {
    constexpr Number size = (2 << 20) + 3, block = 65536, key = UINT64_MAX;
    {
        Cache c(path, scope, id);
        check(c.store_text(key, 9, size, [](Number off, std::span<char> data) {
            check(data.size() <= block, "bounded source read");
            std::fill(data.begin(), data.end(), char('A' + off / block));
            return true;
        }), "stream text into cache");
    }
    Cache c(path, scope, id);
    check(c.read_text(key, 9, block - 2, 5) == "AABBB", "read across chunk boundary");
    check(c.read_text(key, 9, size, 0) == "" && !c.read_text(key, 9, size, 1) &&
          !c.read_text(key, 9, 2, UINT64_MAX) && !c.read_text(key, 8, 0, 1), "range and revision checks");
    check(!c.store_text(key, 8, "old") && !c.store_text(key, 10, size, [](Number off, std::span<char>) {
        return off == 0;
    }) && c.read_text(key, 9, 0, 1) == "A", "aborted stream preserves last version");
    damage(path, "UPDATE vsl_wc1_block SET checksum=0 WHERE idx=10");
    check(c.read_text(key, 9, 0, 1) == "A", "skip unrelated damaged block");
    check(!c.read_text(key, 9, block * 10, 1) && !c.usage().entries, "discard corrupt text on access");
    check(c.store_text(key, UINT64_MAX, "") && c.read_text(key, UINT64_MAX, 0, 0) == "", "full width unsigned version");
    damage(path, "UPDATE vsl_wc1_entry SET size=123 WHERE kind=1");
    check(!c.read_text(key, UINT64_MAX, 0, 0) && !c.usage().entries, "corrupt metadata invalidates empty range");
    check(c.store_text(1, 1, "original"), "seed interrupted update");
    try {
        c.store_text(1, 2, 32, [](Number, std::span<char>) -> bool { throw std::range_error("source failure"); });
        check(false, "callback exception expected");
    } catch (const std::range_error&) {}
    check(c.read_text(1, 1, 0, 8) == "original", "callback exception rolls back transaction");
    c.clear();
}
} // namespace

int main() try {
    const auto root = fs::temp_directory_path() / ("vsl window " + std::to_string(std::random_device{}()));
    check(fs::create_directory(root), "create test directory");
    const auto path = root / u8"\u7a97\u53e3.sqlite";
    Timeline timeline(id);
    for (Number i = 1; i <= 30; ++i) timeline.append(i, i, "post", i);
    restart(path, timeline);
    budgets(path, timeline);
    large_text(path);
    fs::remove(path);
    fs::remove(root);
    std::cout << "Window cache checks passed\n";
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
