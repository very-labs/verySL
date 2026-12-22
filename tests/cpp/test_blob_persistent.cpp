#include "vsl/blob/store.hpp"
#include "vsl/storage/persistent.hpp"
#include "vsl/text/parser.hpp"
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace {
using namespace vsl;
using namespace vsl::storage;
namespace fs = std::filesystem;
void check(bool ok) {
    if (!ok) throw std::runtime_error("external checkpoint invariant failed");
}
template<class F> void rejects(F test) {
    try { test(); } catch (const std::exception&) { return; }
    throw std::runtime_error("expected rejection");
}
struct Directory {
    fs::path path = fs::temp_directory_path() / ("vsl-blob-journal-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Directory() { check(fs::create_directory(path)); }
    ~Directory() {
        std::error_code ec;
        fs::remove_all(path,ec);
    }
};
void flip(const fs::path& path, std::streamoff offset) {
    std::fstream file(path,std::ios::in | std::ios::out | std::ios::binary);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.seekg(offset);
    auto value = file.get();
    file.seekp(offset);
    file.put(static_cast<char>(value ^ 1));
    file.close();
}
void many_segments(const fs::path& root, const compose::SharedSchema& schema) {
    auto db = (root / "many.db").string();
    blob::StoreOptions store;
    store.mmap = false;
    Options options;
    options.blobs = std::make_shared<blob::Store>(root / "many",store);
    options.blob_threshold = 1024;
    constexpr u64 count = 96;
    auto body = [](u64 id) { return std::string(1024,'a') + std::to_string(id); };
    {
        PersistentPublisher p(open_sqlite(db),schema,25,1,options);
        compose::Splice rows{"tasks",0,0,{}};
        for (u64 id = 1; id <= count; ++id) rows.insert.push_back({id,"Task"});
        compose::ChangeSet changes{std::move(rows)};
        for (u64 id = 1; id <= count; ++id) changes.emplace_back(compose::SetField{id,"content",body(id)});
        p.publish(std::move(changes),1);
        p.checkpoint();
        auto refs = p.checkpoint_blobs();
        check(refs.size() == count);
        p.publish({compose::SetField{1,"title",std::string("changed")}},2);
        p.checkpoint();
        check(p.checkpoint_blobs() == refs);
        p.compact();
    }
    for (bool strict : {false,true}) {
        options.verify_blobs = strict;
        PersistentPublisher p(open_sqlite(db),schema,25,1,options);
        check(p.checkpoint_blobs().size() == count && !p.stats().log_records);
        for (u64 id = 1; id <= count; ++id) check(p.view().read_text(id,"content",0) == body(id));
        check(p.view().read_text(1,"content",0) == body(1));
    }
    std::cout << "reopened " << count << " segments without mmap, lazy and strict\n";
}
}

int main(int argc, char** argv) {
    Directory temp;
    auto parsed = text::parse_text("Task : Row { content = \"\", title = \"\" }");
    auto schema = std::make_shared<compose::Schema>(wire::FrozenModel(parsed.model).view());
    many_segments(temp.path,schema);
    if (argc == 2 && std::string_view(argv[1]) == "--many-segments") return 0;
    auto db = (temp.path / "publisher.db").string();
    auto replica = (temp.path / "replica.db").string();
    auto root = temp.path / "segments";
    Options options;
    options.blobs = std::make_shared<blob::Store>(root);
    const std::string body(4u << 20,'a');
    live::Ack head;
    blob::BlobRef ref;
    {
        bool fail = false;
        auto backend = open_sqlite(db,[&](FaultPoint point) {
            if (fail && point == FaultPoint::BeforeCommit) throw Error("injected switch failure");
        });
        PersistentPublisher p(backend,schema,21,1,options);
        p.publish({compose::Splice{"tasks",0,0,{{1,"Task"}}},compose::SetField{1,"content",body},
                   compose::SetField{1,"title",std::string("small")}},1);
        p.start_checkpoint(113);
        rejects([&] { p.checkpoint_blobs(); });
        p.publish({compose::AppendText{1,"content",body.size(),"xyz"}},2);
        while (!p.step_checkpoint(1)) {}
        p.compact();
        check(p.stats().checkpoint_bytes < 2048 && p.stats().log_records == 1);
        check(p.checkpoint_blobs().size() == 1);
        ref = p.checkpoint_blobs().front();
        check(ref.size == body.size());
        head = p.head();
        p.start_checkpoint();
        check(!p.step_checkpoint(1024) && !p.step_checkpoint(1024));
        fail = true;
        rejects([&] { p.step_checkpoint(1024); });
        fail = false;
        check(!p.checkpoint_pending() && p.checkpoint_blobs().front() == ref);
        p.start_checkpoint();
        check(!p.step_checkpoint(1024));
        for (auto segment : options.blobs->list())
            if (segment != ref) check(options.blobs->erase(segment));
        check(!p.step_checkpoint(1024));
        rejects([&] { p.step_checkpoint(1024); });
        check(!p.checkpoint_pending() && p.checkpoint_blobs().front() == ref);
    }
    rejects([&] { PersistentPublisher p(open_sqlite(db),schema,21,1); });
    auto wrong = options;
    wrong.blobs = std::make_shared<blob::Store>(temp.path / "other");
    rejects([&] { PersistentPublisher p(open_sqlite(db),schema,21,1,wrong); });
    auto strict = options;
    strict.verify_blobs = true;
    auto path = root / (std::to_string(ref.id) + ".vsb");
    flip(path,body.size()-1);
    {
        PersistentPublisher p(open_sqlite(db),schema,21,1,options);
        check(p.head() == head && p.stats().replayed_records == 1);
        check(p.view().read_text(1,"content",0,512) == body.substr(0,512));
        check(p.view().read_text(1,"content",body.size(),3) == "xyz");
        rejects([&] { p.view().read_text(1,"content",body.size()-1,1); });
        rejects([&] { p.compact(); });
        rejects([&] { PersistentPublisher bad(open_sqlite(db),schema,21,1,strict); });
        std::cout << "lazy reopen: " << p.stats().checkpoint_bytes << " checkpoint bytes, "
                  << ref.size << " external bytes, damaged final block not read\n";
    }
    flip(path,body.size()-1);
    {
        PersistentPublisher p(open_sqlite(db),schema,21,1,strict);
        p.checkpoint();
        auto refs = p.checkpoint_blobs();
        auto segments = options.blobs->list().size();
        p.checkpoint(111);
        check(p.checkpoint_blobs() == refs && options.blobs->list().size() == segments);
        p.compact();
        check(p.stats().log_records == 0 && p.checkpoint_blobs().front().size == body.size()+3);
        PersistentReplica r(open_sqlite(replica),schema,21,options);
        auto reader = r.reader();
        auto network = p.begin_checkpoint();
        while (!network.done()) check(reader.append(network.next(65536)).delivery == live::Delivery::Applied);
        check(r.install(reader).delivery == live::Delivery::Applied && r.ack() == head);
        check(r.stats().checkpoint_bytes < 2048 && r.checkpoint_blobs().size() == 1);
    }
    {
        PersistentReplica r(open_sqlite(replica),schema,21,options);
        auto text = r.view().text_reader(1,"content");
        check(text.ref() == r.checkpoint_blobs().front() && text.read(body.size()-1,4) == "axyz");
        auto refs = r.checkpoint_blobs();
        r.checkpoint();
        check(r.checkpoint_blobs() == refs);
    }
    {
        auto inline_only = options;
        inline_only.blob_threshold = SIZE_MAX;
        PersistentPublisher p(open_sqlite(db),schema,21,1,inline_only);
        p.checkpoint();
        check(p.checkpoint_blobs().empty());
    }
    PersistentPublisher restored(open_sqlite(db),schema,21,1);
    check(restored.head() == head && restored.view().read_text(1,"content",body.size()-1,4) == "axyz");
}
