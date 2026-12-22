#pragma once
#include <vsl/blob/chunks.hpp>
#include <vsl/blob/extents.hpp>
#include <vsl/window/window.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace vsl::window {
namespace manifest_detail {
inline void check(bool valid) { if (!valid) throw std::invalid_argument("invalid block manifest"); }
inline void put(Packet& out,Number n) {
    for (int i=0;i<8;++i,n>>=8) out.push_back(static_cast<std::uint8_t>(n));
}
inline Number get(blob::Bytes& in) {
    check(in.size()>=8);
    Number n=0;
    for (int i=7;i>=0;--i) n=(n<<8)|in[i];
    in=in.subspan(8);
    return n;
}
inline Packet header(TextReference t) {
    Packet out{'V','B','M',1};
    auto a=t.identity;
    for (auto n:{a.collection,a.epoch,a.ordering,a.scope,a.baseline,t.id,t.revision,t.bytes,t.hash}) put(out,n);
    return out;
}
struct Receiver final : blob::Writer {
    std::vector<blob::Extent> parts;
    Number length=0, digest=blob::seed;
    Number size() const noexcept override {return length;}
    std::optional<Number> prefix_hash() const override {return digest;}
    void reuse(const blob::Reader& r,Number off,Number n) {
        r.chunks(off,n,65536,[&](blob::ByteView v){digest=blob::hash(v.bytes(),digest);});
        blob::detail::Directory::retain(parts,r,off,n);
        check(parts.size()<=max_packet_items);
        length+=n;
    }
    void append(blob::Bytes b) override {
        reuse(blob::Reader::memory(std::string(reinterpret_cast<const char*>(b.data()),b.size())),0,b.size());
    }
    blob::Reader finish() override {return blob::from_extents({0,0,length,digest},std::move(parts));}
};
}
inline Packet block_manifest(const Timeline& timeline,TextReference target,bool content_defined=false) {
    using namespace manifest_detail;
    auto row=timeline.find(target.id);
    check(row && row->reference==target);
    auto out=header(target);
    if (content_defined) out[3]=2;
    blob::scan_chunks(timeline.text_reader(target.id),content_defined,[&](Number,Number n,Number hash) {
        check(out.size()<76+16*max_packet_items);
        put(out,n); put(out,hash);
    });
    put(out,blob::hash(out));
    return out;
}
using FetchBlock = std::function<SharedPacket(const TextReference&,Number,std::size_t)>;
inline blob::Reader sync_blocks(TextReference base,const blob::Reader& cached,TextReference target,
                                blob::Bytes manifest,Number max_missing,const FetchBlock& fetch) {
    using namespace manifest_detail;
    check(bool(fetch) &&
          base.identity.collection && base.identity.epoch && base.id && base.revision && base.bytes &&
          base.identity==target.identity && base.id==target.id && base.revision<target.revision &&
          cached.ref()==blob::BlobRef{base.id,base.revision,base.bytes,base.hash});
    auto expected=header(target);
    bool cdc=manifest.size()>=4 && manifest[3]==2;
    if (cdc) expected[3]=2;
    check(manifest.size()>=100 && manifest.size()<=84+16*max_packet_items && (manifest.size()-84)%16==0 &&
          std::equal(expected.begin(),expected.end(),manifest.begin()));
    auto footer=manifest.last(8);
    check(blob::hash(manifest.first(manifest.size()-8))==get(footer));
    manifest=manifest.subspan(expected.size(),manifest.size()-84);
    auto remaining=target.bytes;
    for (auto in=manifest;!in.empty();) {
        auto n=get(in);
        get(in);
        check(n && n<=65536 && n<=remaining && (in.empty() || n>=(cdc?16384u:65536u)));
        remaining-=n;
    }
    check(!remaining);
    std::map<std::pair<Number,Number>,Number> local;
    blob::scan_chunks(cached,cdc,[&](Number pos,Number n,Number hash){
        if (local.size()<max_packet_items) local.try_emplace(std::pair{n,hash},pos);
    });
    Receiver out;
    while (!manifest.empty()) {
        auto n=get(manifest),hash=get(manifest);
        if (auto it=local.find({n,hash});it!=local.end()) out.reuse(cached,it->second,n);
        else {
            check(n<=max_missing);
            max_missing-=n;
            auto packet=fetch(target,out.size(),static_cast<std::size_t>(n));
            check(packet && packet->size()==TextReader::overhead+n);
            TextReader reader(target,out);
            check(reader.append(*packet)==Status::Applied &&
                  blob::hash(blob::Bytes(*packet).subspan(TextReader::overhead-8,static_cast<std::size_t>(n)))==hash);
        }
    }
    check(out.size()==target.bytes && out.digest==target.hash);
    return out.finish().identified(target.id,target.revision);
}
}
