#include <vsl/blob/store.hpp>
#include <vsl/blob/immutable.hpp>
#include <vsl/window/window.hpp>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace {
using namespace vsl;
using Clock = std::chrono::steady_clock;
void check(bool v) { if (!v) throw std::runtime_error("blob stream invariant"); }
void plain_file(const std::filesystem::path& path) {
    { std::ofstream out(path,std::ios::binary); out << "example"; check(bool(out)); }
    blob::BlobRef ref{1,2,7,blob::hash(blob::bytes("example"))};
    auto view = blob::open_immutable(path,ref).try_view(1,3).value();
    blob::StoreOptions options;
    options.max_mapping_bytes = 1;
    auto reader = blob::open_immutable(path,ref,options);
    check(!reader.try_view(1,3) && reader.read(1,3)=="xam" && reader.verify());
    ref.hash++;
    check(!blob::open_immutable(path,ref).verify());
    check(view.text()=="xam" && reader.verify());
    reader = {};
    view = {};
    check(std::filesystem::remove(path));
}
double elapsed(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}
blob::BlobRef seed_file(const blob::Store& store, std::size_t mib) {
    auto out = store.begin();
    std::string chunk(65536, 'x');
    for (std::size_t i = 0; i < mib * 16; ++i) {
        chunk.front() = static_cast<char>(i % 97);
        out->append(blob::bytes(chunk));
    }
    return out->finish().ref();
}
void transfer(const std::filesystem::path& dir, std::size_t mib, std::string_view mode) {
    blob::StoreOptions options;
    options.mmap = mode != "file";
    if (mode == "mapped") options.max_mapping_bytes = UINT64_MAX;
    auto t = Clock::now();
    auto ref = seed_file(blob::Store(dir, options), mib);
    auto write_ms = elapsed(t);
    auto store = blob::Store(dir, options);
    t = Clock::now();
    window::Timeline timeline({1,2,3,4,5});
    timeline.append_blob(1,1,store.open(ref),1);
    timeline.append_text(1,ref.size,"tail",2);
    auto page = window::encode(timeline.latest(1));
    auto text = window::decode(*page).records.at(0).reference.value();
    check(page->size()==153 && text.bytes==ref.size+4);
    auto ready_ms = elapsed(t);
    t = Clock::now();
    check(timeline.text_reader(1).read(1,512)==std::string(512,'x'));
    check(timeline.text_reader(1).read(ref.size-1,5)=="xtail");
    auto preview_ms = elapsed(t);
    t = Clock::now();
    blob::BlobRef token;
    {
        auto first = store.stage();
        window::TextReader incoming(text,*first);
        check(incoming.append(*timeline.read_chunk(text,0,32768))==window::Status::Applied);
        token = first->checkpoint();
        first->append(blob::bytes("unconfirmed bytes"));
    }
    auto out = store.resume(token);
    window::TextReader sink(text,*out);
    check(sink.offset()==32768);
    check(sink.append(*timeline.read_chunk(text,0,32768))==window::Status::Stale);
    while (!sink.complete()) {
        auto n = std::min<std::uint64_t>(64*1024,text.bytes-sink.offset());
        auto frame = timeline.read_chunk(text,sink.offset(),static_cast<std::size_t>(n));
        check(frame && frame->size() <= n+window::TextReader::overhead);
        check(sink.append(*frame)==window::Status::Applied);
    }
    auto received = out->finish().ref();
    check(received.size==text.bytes && received.hash==text.hash);
    auto transfer_ms = elapsed(t);
    auto copy = store.open(received);
    check(copy.read(ref.size-1,5)=="xtail" && copy.verify());
    check(store.erase(ref) && store.erase(received));
    check(timeline.text_reader(1).read(65536,1)==std::string(1,'\1'));
    std::cout << "MiB=" << mib << " mode=" << mode << " write_ms=" << write_ms
              << " open_append_page_ms=" << ready_ms << " preview_ms=" << preview_ms
              << " transfer_ms=" << transfer_ms << '\n';
}
}
int main(int argc, char** argv) {
    window::Timeline a({1,1},0,0);
    a.append(1,1,std::string(64,'a'),1);
    auto b = a;
    b.append_text(1,64,"b",2);
    auto hold = b.text_reader(1).try_view(0,64).value();
    a.append_text(1,64,std::string(1024,'x'),2);
    check(hold.text()==std::string(64,'a') && b.text_reader(1).verify());
    bool limited = false;
    for (unsigned i=0; i<100; ++i) {
        b.append_text(1,65+i,"c",3);
        try { b.revise_blob(1,b.text_reader(1),3); }
        catch (const std::length_error&) { limited = true; break; }
    }
    check(limited && b.text_reader(1).verify());
    auto mib = argc > 1 ? std::stoul(argv[1]) : 4UL;
    check(mib && mib <= 4096);
    auto mode = argc < 3 ? std::string_view("both") : std::string_view(argv[2]);
    check(mode=="mapped" || mode=="file" || mode=="both" || mode=="auto");
    auto dir = std::filesystem::temp_directory_path() / ("vsl-stream-" + std::to_string(Clock::now().time_since_epoch().count()));
    check(std::filesystem::create_directory(dir));
    plain_file(dir / "immutable.txt");
    check(std::filesystem::create_directories(dir / "target" / "child"));
    std::error_code ec;
    std::filesystem::create_directory_symlink(dir / "target" / "child",dir / "alias",ec);
    if (!ec) {
        blob::Store via_link(dir / "alias" / ".." / "segments");
        check(std::filesystem::remove(dir / "target" / "segments"));
        check(std::filesystem::remove(dir / "alias"));
    }
    check(std::filesystem::remove(dir / "target" / "child"));
    check(std::filesystem::remove(dir / "target"));
    if (mode=="both") {
        transfer(dir,mib,"mapped");
        transfer(dir,mib,"file");
    } else transfer(dir,mib,mode);
    check(std::filesystem::remove(dir));
}
