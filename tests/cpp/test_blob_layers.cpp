#include <vsl/blob/store.hpp>
#include <vsl/blob/extents.hpp>
#include <vsl/storage/persistent.hpp>
#include <vsl/text/parser.hpp>
#include <vsl/window/cache.hpp>
#include <vsl/window/delta.hpp>
#include <vsl/window/manifest.hpp>
#include <array>
#include <vsl/wire/model_view.hpp>
#include <chrono>
#include <ctime>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>

namespace {
using namespace vsl;
namespace fs = std::filesystem;
#define check(b) do { if (!(b)) throw std::runtime_error(#b); } while (false)
struct Temp {
    fs::path root = fs::temp_directory_path() / ("vsl-layers-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() { check(fs::create_directory(root)); }
    ~Temp() { std::error_code ec; fs::remove_all(root,ec); }
    u64 bytes() const {
        u64 n = 0;
        for (auto& e : fs::directory_iterator(root/"data")) n += e.file_size();
        return n;
    }
    std::int64_t database(const std::string& name) const {
        std::int64_t total = 0;
        for (const auto& e : fs::directory_iterator(root))
            if (e.path().filename().string().starts_with(name)) total += e.file_size();
        return total;
    }
};
void cache_edges() {
    Temp tmp;
    window::Identity identity{1,2,3,4,5};
    window::Cache cache(tmp.root/"cache.db",{"host","user","posts",1},identity);
    auto previous = blob::Reader::memory(std::string(65536,'a')).identified(1,1);
    check(cache.store_blob(1,1,previous));
    auto held = cache.open_blob(1,1).value();
    auto ref = [&](const blob::Reader& r) {
        return window::TextReference{identity,1,r.ref().revision,r.size(),r.ref().hash};
    };
    for (u64 rev=2; rev<=72; ++rev) {
        std::string bytes(rev==2 ? 131073 : 1,'b');
        auto target = ref(previous);
        target.revision = rev;
        target.bytes += bytes.size();
        target.hash = blob::hash(blob::bytes(bytes),target.hash);
        window::AppendWriter writer(ref(previous),previous,target,bytes.size());
        writer.append(blob::bytes(bytes));
        auto next = writer.finish();
        if (rev==2) {
            auto wrong = next.ref();
            ++wrong.hash;
            check(!cache.append_blob(previous.ref(),blob::from_extents(wrong,{{next,0,next.size()}})));
            check(cache.open_blob(1,1)->verify());
        }
        check(cache.append_blob(previous.ref(),next) && !cache.append_blob(previous.ref(),next));
        previous = next;
    }
    check(held.verify() && previous.verify() && cache.open_blob(1,72)->verify());
}
void sync_test() {
    constexpr size_t block=65536;
    auto old=blob::Reader::memory(std::string(block,'a')+std::string(block,'b')+std::string(block,'c'));
    std::array<blob::ReadRange,4> ranges{{{6,4},{0,8},{50,10,3},{7,0}}};
    auto batch=blob::prefetch(old,ranges,20);
    check(batch.reads==2 && batch.bytes==20 && batch.views[0].text()=="aaaa" && batch.views[2].size()==10);
    auto merged=blob::prefetch(old,ranges,64,48);
    check(merged.reads==1 && merged.bytes==60 && merged.views[2].size()==10);
    auto rejects=[](auto action){try {action();} catch(const std::exception&){return true;} return false;};
    check(rejects([&]{blob::prefetch(old,ranges,19);}));
    std::array<blob::ReadRange,1> oob{{{old.size(),1}}};
    check(rejects([&]{blob::prefetch(old,oob,64);}));
    window::Timeline t({1,2,3,4,5});
    t.append_blob(1,1,old,1);
    auto base=*t.find(1)->reference;
    old=old.identified(1,base.revision);
    auto expected=std::string(block,'c')+std::string(block,'x')+std::string(block,'a')+"!";
    t.revise_blob(1,blob::Reader::memory(expected),2);
    auto target=*t.find(1)->reference;
    auto manifest=window::block_manifest(t,target);
    u64 transferred=0;
    auto fetch=[&](auto ref,u64 offset,size_t n){transferred+=n;return t.read_chunk(ref,offset,n);};
    check(rejects([&]{window::sync_blocks(base,old,target,manifest,block+1,{});}));
    auto result=window::sync_blocks(base,old,target,manifest,block+1,fetch);
    check(result.materialize()==expected && transferred==block+1);
    std::cout << "manifest=" << manifest.size() << " requested=" << transferred << " total=" << expected.size() << '\n';
    check(rejects([&]{window::sync_blocks(base,old,target,manifest,block,fetch);}));
    manifest.back()^=1;
    check(rejects([&]{window::sync_blocks(base,old,target,manifest,block+1,fetch);}));
    check(rejects([&]{window::sync_blocks(base,old,target,blob::Bytes(manifest).first(80),block+1,fetch);}));
    auto bad_magic=manifest;
    bad_magic.back()^=1;
    bad_magic[0]='X';
    check(rejects([&]{window::sync_blocks(base,old,target,bad_magic,block+1,fetch);}));
}
void content_chunks() {
    Temp tmp;
    std::string a(2<<20,' ');
    u64 state=8989;
    for (auto& c:a) {
        state=state*6364136223846793005ULL+1;
        c=static_cast<char>(' '+(state>>32)%90);
    }
    auto b="XYZ"+a;
    window::Timeline t({1,2,3,4,5});
    t.append_blob(1,1,blob::Reader::memory(a),1);
    auto base=*t.find(1)->reference;
    auto old=t.text_reader(1).identified(1,base.revision);
    t.revise_blob(1,blob::Reader::memory(b),2);
    auto target=*t.find(1)->reference;
    u64 total=0;
    auto m=window::block_manifest(t,target,true);
    auto result=window::sync_blocks(base,old,target,m,131072,[&](auto ref,u64 pos,size_t n){
        total+=n;
        return t.read_chunk(ref,pos,n);
    });
    check(result.materialize()==b && total<=131072);
    auto parsed=text::parse_text("Task : Row { content = \"\" }");
    auto schema=std::make_shared<compose::Schema>(wire::FrozenModel(parsed.model).view());
    storage::Options o;
    o.deduplicate_blobs=o.verify_blobs=true;
    o.blobs=std::make_shared<blob::Store>(tmp.root/"data");
    auto db=(tmp.root/"dedup.db").string();
    {
        storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,o);
        p.publish({compose::Splice{"tasks",0,0,{{1,"Task"},{2,"Task"}}},
                   compose::SetField{1,"content",a},compose::SetField{2,"content",b}},1);
        p.checkpoint();
        p.compact();
        check(tmp.bytes()<a.size()+180000);
        std::cout << "cdc_manifest=" << m.size() << " requested=" << total << " physical=" << tmp.bytes()
                  << " logical=" << a.size()+b.size() << '\n';
    }
    storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,o);
    check(p.view().text_reader(1,"content").materialize()==a);
    check(p.view().text_reader(2,"content").materialize()==b);
    auto start=tmp.bytes();
    p.publish({compose::Splice{"tasks",2,0,{{3,"Task"}}},compose::SetField{3,"content",a}},2);
    p.checkpoint();
    p.compact();
    check(tmp.bytes()-start<16384);
    std::cout << "restart_duplicate_growth=" << tmp.bytes()-start << '\n';
}
void many_fields() {
    Temp tmp;
    auto parsed=text::parse_text("Task : Row { content = \"\" }");
    auto schema=std::make_shared<compose::Schema>(wire::FrozenModel(parsed.model).view());
    storage::Options o;
    o.pack_bytes=16384;
    o.blob_threshold=1024;
    o.blobs=std::make_shared<blob::Store>(tmp.root/"data");
    auto db=(tmp.root/"many.db").string();
    {
        storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,o);
        compose::Splice rows{"tasks",0,0,{}};
        for (u64 i=1;i<=128;++i) rows.insert.push_back({i,"Task"});
        for (u64 rev=1;rev<=2;++rev) {
            compose::ChangeSet batch;
            if (rev==1) batch.emplace_back(rows);
            for (u64 i=1;i<=128;++i)
                batch.emplace_back(compose::SetField{i,"content",std::string(1024,char('a'+(i+rev)%26))});
            p.publish(batch,rev);
            p.checkpoint();
            check(p.checkpoint_blobs().size()==8);
        }
        std::cout << "pack_fields=128 active_segments=" << p.checkpoint_blobs().size() << '\n';
    }
    o.pack_bytes=0;
    o.verify_blobs=true;
    storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,o);
    for (u64 i=1;i<=128;++i)
        check(p.view().text_reader(i,"content").materialize()==std::string(1024,char('a'+(i+2)%26)));
}
void ranges() {
    Temp tmp;
    auto parsed = text::parse_text("Task : Row { content = \"\" }");
    auto schema = std::make_shared<compose::Schema>(wire::FrozenModel(parsed.model).view());
    storage::Options o;
    o.pack_bytes = 1<<20;
    o.incremental_blobs = o.verify_blobs = true;
    o.blobs = std::make_shared<blob::Store>(tmp.root/"data");
    auto db = (tmp.root/"ranges.db").string();
    std::string a(131072,'a'), b(65536,'b');
    {
        storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,o);
        p.publish({compose::Splice{"tasks",0,0,{{1,"Task"},{2,"Task"}}},
                   compose::SetField{1,"content",a},compose::SetField{2,"content",b}},1);
        p.checkpoint();
        check(p.checkpoint_blobs().size()==1);
        auto held=p.view().text_reader(1,"content");
        auto disk=tmp.bytes();
        p.publish({compose::ReplaceRange{1,"content",65535,2,"xyz"}},2);
        check(held.materialize()==a);
        a.replace(65535,2,"xyz");
        p.checkpoint();
        check(tmp.bytes()-disk<1024);
        p.compact();
        p.publish({compose::InsertRange{1,"content",0,"!"},compose::EraseRange{1,"content",3,5},
                   compose::AppendText{1,"content",a.size()-4,"#"}},3);
        a.insert(0,"!").erase(3,5).append("#");
        check(p.stats().log_bytes<1024);
        std::cout << "pack_fields=2 files=1 range_log=" << p.stats().log_bytes << '\n';
    }
    o.pack_bytes=0;
    storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,o);
    check(p.view().text_reader(1,"content").materialize()==a);
    check(p.view().text_reader(2,"content").materialize()==b);
    bool failed=false;
    try { p.publish({compose::EraseRange{1,"content",a.size(),1}},4); }
    catch (const std::exception&) { failed=true; }
    check(failed && p.view().text_reader(1,"content").materialize()==a);
    for (u64 i=4;i<80;++i) {
        p.publish({compose::AppendText{1,"content",a.size(),"z"},compose::ReplaceRange{1,"content",2,1,"q"}},i);
        a+='z';
    }
    a[2]='q';
    check(p.view().text_reader(1,"content").materialize()==a);
    p.publish({compose::EraseRange{2,"content",0,b.size()}},80);
    check(p.view().text_reader(2,"content").size()==0);
    p.publish({compose::InsertRange{2,"content",0,"restored"}},81);
    check(p.view().text_reader(2,"content").materialize()=="restored");
    p.checkpoint();
}
void run(bool incremental, bool edits) {
    Temp tmp;
    auto model = text::parse_text("Task : Row { content = \"\" }");
    auto view = wire::FrozenModel(model.model).view();
    auto schema = std::make_shared<compose::Schema>(view);
    storage::Options opts;
    opts.incremental_blobs = incremental;
    auto stats = std::make_shared<blob::BlockStats>();
    opts.blobs = std::make_shared<blob::Store>(tmp.root/"data",blob::StoreOptions{.mmap=false,.stats=stats});
    auto db = (tmp.root/"pub.db").string();
    std::string body(4u<<20,'a');
    body[123]='b';
    {
        storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,opts);
        p.publish({compose::Splice{"tasks",0,0,{{1,"Task"}}},compose::SetField{1,"content",body}},1);
        p.checkpoint();
        auto start = tmp.bytes();
        p.publish({compose::AppendText{1,"content",body.size(),"xy"}},2);
        body += "xy";
        p.checkpoint();
        if (incremental) check(tmp.bytes()-start < 512);
    }
    {
        storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,opts);
        window::Identity identity{1,2,3,4,5};
        window::Timeline timeline(identity);
        auto input = p.view().text_reader(1,"content");
        timeline.append_blob(1,1,input,1);
        auto base = *timeline.find(1)->reference;
        window::Cache cache(tmp.root/"client.db",{"host","user","posts",1},identity);
        check(cache.store_blob(1,base.revision,input));
        auto cached = cache.open_blob(1,base.revision).value();
        stats->checked_bytes = 0;
        auto disk = tmp.bytes();
        auto client = tmp.database("client.db"), server = tmp.database("pub.db");
        auto cpu = std::clock();
        p.publish({compose::AppendText{1,"content",body.size(),"xyz"}},3);
        timeline.revise_blob(1,p.view().text_reader(1,"content"),2);
        body += "xyz";
        p.checkpoint();
        auto target = *timeline.find(1)->reference;
        u64 wire = 0;
        auto receive = [&](blob::Writer& out) {
            window::TextReader reader(target,out);
            while (!reader.complete()) {
                auto frame = timeline.read_chunk(target,reader.offset(),65536);
                wire += frame->size();
                check(reader.append(*frame)==window::Status::Applied);
            }
            return out.finish();
        };
        if (incremental) {
            window::AppendWriter out(base,cached,target,3);
            auto updated = receive(out);
            check(cache.append_blob(cached.ref(),updated));
            check(wire==window::TextReader::overhead+3 && tmp.bytes()-disk<512 && stats->checked_bytes<1024);
        } else {
            auto out = blob::memory_writer();
            auto updated = receive(*out);
            check(cache.store_blob(1,target.revision,updated));
        }
        auto elapsed = 1000.0*(std::clock()-cpu)/CLOCKS_PER_SEC;
        std::cout << (incremental ? "incremental" : "full") << " cpu_ms=" << elapsed
                  << " segment_growth=" << tmp.bytes()-disk << " checked=" << stats->checked_bytes
                  << " wire=" << wire << " client_growth=" << tmp.database("client.db")-client
                  << " server_growth=" << tmp.database("pub.db")-server << '\n';
        check(cached.read(cached.size()-2,2)=="xy");
        check(cache.open_blob(1,target.revision)->materialize()==body);
        check(cache.read_text(1,target.revision,body.size()-5,5)=="xyxyz");
    }
    if (!incremental || !edits) {
        storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,opts);
        check(p.view().text_reader(1,"content").materialize()==body);
        return;
    }
    for (int i=0; i<3; ++i) {
        storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,opts);
        check(p.view().text_reader(1,"content").materialize()==body);
        if (!i) body[123]='c';
        else if (i==1) body.insert(11,"XYZ");
        else body.erase(11,3);
        p.publish({compose::SetField{1,"content",body}},4+i);
        auto disk = tmp.bytes();
        stats->checked_bytes = 0;
        p.checkpoint();
        std::cout << "edit=" << i << " segment_growth=" << tmp.bytes()-disk << " checked=" << stats->checked_bytes << '\n';
        check(tmp.bytes()-disk<1024);
        p.compact();
    }
    opts.verify_blobs = true;
    storage::PersistentPublisher p(storage::open_sqlite(db),schema,7,1,opts);
    check(p.view().text_reader(1,"content").materialize()==body);
    body.resize(65536);
    p.publish({compose::SetField{1,"content",body}},7);
    p.checkpoint();
    auto refs = p.checkpoint_blobs();
    check(refs.size()==1 && refs.front().size==body.size());
    p.publish({compose::SetField{1,"content",std::string(65536,'z')}},8);
    {
        std::fstream file(tmp.root/"data"/(std::to_string(refs.front().id)+".vsb"),
                          std::ios::in|std::ios::out|std::ios::binary);
        check(file.put('X'));
    }
    p.checkpoint();
    p.compact();
    check(p.checkpoint_blobs().front().id!=refs.front().id);
}
}
int main(int argc,char** argv) {
    using namespace vsl;
    auto parsed = text::parse_text("A : Row { B = 1, B = 2 }\nC = 3");
    wire::ChildIndex root(wire::FrozenModel(parsed.model).view(),0);
    auto a = root.find("A");
    check(a && !root.find("B") && root.find("C"));
    wire::ChildIndex child(root.view(),a);
    check(child.find("B") && child.find("B")==root.view().find_child(a,"B"));
    if (argc==1) { ranges(); many_fields(); sync_test(); content_chunks(); cache_edges(); }
    if (argc==1 || std::string(argv[1])=="full") run(false,false);
    if (argc==1 || std::string(argv[1])=="delta") run(true,argc==1);
}
