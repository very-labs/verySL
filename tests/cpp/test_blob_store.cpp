#include <vsl/blob/store.hpp>
#include "../journal_faults/process.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {
using namespace vsl::blob;
namespace fs = std::filesystem;
void require(bool test) {
    if (!test) throw std::runtime_error("blob store check failed");
}
template<class Fn> void fails(Fn fn) {
    try { fn(); } catch (const std::exception&) { return; }
    throw std::runtime_error("blob store did not reject invalid operation");
}
struct Temp {
    fs::path path = fs::temp_directory_path() / ("vsl-seg-" + std::to_string(std::random_device{}()));
    Temp() { require(fs::create_directory(path)); }
    ~Temp() { std::error_code ec; fs::remove_all(path, ec); }
};
constexpr std::size_t block = 65536;
std::string sample() {
    std::string value(block * 2 + 177, '\0');
    for (std::size_t i = 0; i < value.size(); ++i) value[i] = static_cast<char>(i % 251);
    return value;
}
void ranges(const fs::path& path) {
    Store store(path);
    const auto data = sample();
    auto writer = Store(path).begin();
    for (std::size_t i = 0; i < data.size(); i += 1237)
        writer->append(bytes(data).subspan(i, std::min<std::size_t>(1237, data.size() - i)));
    require(store.list().empty());
    auto reader = writer->finish();
    fails([&] { writer->finish(); });
    fails([&] { writer->append({}); });
    const auto ref = reader.ref();
    require(ref.hash == hash(bytes(data)) && reader.size() == data.size());
    require(store.list() == std::vector<BlobRef>{ref});
    require(reader.verify(1777));
    auto view = reader.try_view(block - 1, block + 42);
    require(view && view->text() == data.substr(block - 1, block + 42));
    auto file = Store(path, {.mmap = false}).open(ref);
    require(!file.try_view(0, 1));
    require(file.verify(777) && file.read(block - 30, 1024) == data.substr(block - 30, 1024));
    require(!Store(path, {.max_mapping_bytes = 1024}).open(ref).try_view(0, 1));
    fails([&] { Store(path, {.max_bytes = 100}).open(ref); });
    fails([&] { file.read(ref.size, 1); });
    auto altered = ref;
    altered.hash ^= 1;
    fails([&] { store.open(altered); });
    fails([&] { store.erase(altered); });
    reader = {};
    require(store.erase(ref));
    require(store.list().empty());
    fails([&] { store.open(ref); });
    require(view->text() == data.substr(block - 1, block + 42));
    require(file.materialize() == data);
    view.reset();
    file = {};
    require(!store.erase(ref));
    store.collect_retired();
    require(fs::is_empty(path));
    auto empty = store.begin()->finish();
    require(store.open(empty.ref()).verify() && empty.size() == 0);
    auto limited = Store(path, {.max_bytes = 4}).begin();
    fails([&] { limited->append(bytes("12345")); });
    limited->append(bytes("1234"));
    require(limited->finish().materialize() == "1234");
}
void staging(const fs::path& path, const char* exe) {
    Store store(path);
    auto staged = store.stage();
    auto text = sample();
    staged->append(bytes(text));
    auto token = staged->checkpoint();
    journal_faults::crash_child(exe, "lock", path.parent_path().filename().string());
    fails([&] { store.resume(token); });
    fails([&] { store.discard(token.id); });
    staged->append(bytes("unacknowledged"));
    staged.reset();
    auto bad = token;
    bad.hash ^= 42;
    fails([&] { Store(path).resume(bad); });
    require(store.list().empty());
    auto next = Store(path).resume(token);
    next->append(bytes("tail"));
    auto reader = next->finish();
    require(reader.verify() && reader.materialize() == text + "tail");
    fails([&] { store.resume(token); });
    token = store.stage()->checkpoint();
    require(store.discard(token.id) && !store.discard(token.id));
}
void lazy(const fs::path& path) {
    Store store(path);
    const auto data = sample();
    auto writer = store.begin();
    writer->append(bytes(data));
    auto ref = writer->finish().ref();
    auto bad = ref;
    bad.hash ^= 1;
    fails([&] { store.open_lazy(bad); });
    fails([&] { Store(path, {.max_bytes = 1}).open_lazy(ref); });
    auto view = Store(path).open_lazy(ref).try_view(block - 1, 19);
    require(view && view->text() == data.substr(block - 1, 19));
    for (auto options : {StoreOptions{.mmap = false}, StoreOptions{.max_mapping_bytes = 1}}) {
        std::vector<Reader> readers;
        for (int i = 0; i < 1024; ++i) readers.push_back(Store(path, options).open_lazy(ref));
        require(!readers.front().try_view(0, 1));
        require(readers.front().read(block - 1, 19) == data.substr(block - 1, 19));
        require(readers.back().verify());
    }
    view.reset();
    auto stale = store.open_lazy(ref);
    require(store.erase(ref));
    fails([&] { stale.read(0, 1); });
    fails([&] { stale.try_view(0, 1); });
    fails([&] { store.open_lazy(ref); });
}
void corruption(const fs::path& path) {
    Store store(path);
    auto writer = store.begin();
    writer->append(bytes(sample()));
    auto ref = writer->finish().ref();
    const auto file = path / (std::to_string(ref.id) + ".vsb");
    {
        std::fstream change(file, std::ios::in | std::ios::out | std::ios::binary);
        change.seekp(2 * block);
        change.put('!');
        require(change.good());
    }
    for (bool mapped : {true, false}) {
        Store backend(path, {.mmap = mapped});
        for (auto reader : {backend.open(ref), backend.open_lazy(ref)}) {
            require(reader.read(0, 100) == sample().substr(0, 100));
            fails([&] { reader.read(2 * block, 1); });
            fails([&] { reader.verify(); });
            if (mapped) fails([&] { reader.try_view(2 * block, 1); });
        }
    }
    fs::resize_file(file, fs::file_size(file) - 1);
    fails([&] { store.open(ref); });
    fails([&] { store.open_lazy(ref); });
    fails([&] { store.list(); });
}
void faults(const fs::path& path) {
    for (auto event : {StoreEvent::BeforeSync, StoreEvent::BeforePublish, StoreEvent::AfterPublish}) {
        StoreOptions opt;
        BlobRef observed;
        opt.hook = [&](StoreEvent point, BlobRef ref) {
            if (event == point) {
                observed = ref;
                throw std::runtime_error("injected I/O failure");
            }
        };
        auto writer = Store(path, opt).stage();
        writer->append(bytes("before"));
        auto token = writer->checkpoint();
        writer->append(bytes("after"));
        fails([&] { writer->finish(); });
        writer.reset();
        Store reopened(path);
        require(observed.id == token.id);
        if (event == StoreEvent::AfterPublish) {
            require(reopened.open(observed).materialize() == "beforeafter");
            require(reopened.erase(observed));
        } else {
            require(reopened.list().empty());
            auto resumed = reopened.resume(token);
            require(resumed->size() == 6);
            auto ref = resumed->finish().ref();
            require(reopened.open(ref).materialize() == "before");
            require(reopened.erase(ref));
        }
    }
}
void crash(const std::string& scenario, const fs::path& path) {
    if (scenario == "lock") {
        Store store(path);
        auto ids = store.pending();
        require(ids.size() == 1);
        auto data = sample();
        fails([&] { store.resume({ids.front(), 1, data.size(), hash(bytes(data))}); });
        fails([&] { store.discard(ids.front()); });
        std::_Exit(journal_faults::crash_code);
    }
    StoreOptions options;
    options.hook = [&](StoreEvent event, BlobRef) {
        if (std::to_string(static_cast<int>(event)) == scenario) std::_Exit(journal_faults::crash_code);
    };
    auto writer = Store(path, options).stage();
    writer->append(bytes("valid"));
    writer->checkpoint();
    writer->append(bytes("-more"));
    writer->finish();
}
void process_faults(const char* exe, const fs::path& path) {
    for (int i = 0; i < 3; ++i) {
        journal_faults::crash_child(exe, std::to_string(i), path.parent_path().filename().string());
        Store store(path);
        auto ids = store.pending();
        if (i == 2) {
            auto refs = store.list();
            require(ids.empty() && refs.size() == 1);
            require(store.open(refs.front()).materialize() == "valid-more");
        } else {
            require(ids.size() == 1 && store.list().empty());
            auto restored = store.resume({ids[0], 1, 5, hash(bytes("valid"))});
            auto ref = restored->finish().ref();
            require(store.open(ref).materialize() == "valid");
            require(store.erase(ref));
        }
    }
}
void large(const fs::path& path, bool mapped) {
    const auto data = std::string(block, 'Z');
    auto writer = Store(path).begin();
    for (int i = 0; i < 16384; ++i) writer->append(bytes(data));
    auto ref = writer->finish().ref();
    auto file = Store(path).open(ref);
    require(!file.try_view(0, 10) && file.size() == (1ULL << 30));
    require(file.read(ref.size - 512, 512) == data.substr(0, 512));
    require(file.verify());
    if (mapped) {
        auto lazy = Store(path, {.max_mapping_bytes = 1ULL << 30}).open(ref);
        auto preview = lazy.try_view(0, 512);
        require(preview && preview->text() == data.substr(0, 512));
    }
}
}
int main(int argc, char** argv) try {
    if (argc == 3) {
        const auto subdir = std::string_view(argv[1]) == "lock" ? "stage" : "process";
        crash(argv[1], fs::temp_directory_path() / argv[2] / subdir);
        return 1;
    }
    Temp temp;
    ranges(temp.path / "range");
    staging(temp.path / "stage", argv[0]);
    corruption(temp.path / "corrupt");
    lazy(temp.path / "lazy");
    faults(temp.path / "faults");
    process_faults(argv[0], temp.path / "process");
    if (argc > 1) large(temp.path / "large", std::string_view(argv[1]) == "--large");
    std::cout << "blob store OK\n";
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
