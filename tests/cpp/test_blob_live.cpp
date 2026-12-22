#include "vsl/blob/blob.hpp"
#include "vsl/compose/edit_layer.hpp"
#include "vsl/live/checkpoint.hpp"
#include "vsl/text/parser.hpp"
#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::compose;
using namespace vsl::live;

void check(bool ok) {
    if (!ok) throw std::runtime_error("blob live invariant");
}
template<class F> void rejects(F f) {
    try { f(); } catch (const std::logic_error&) { return; }
    throw std::runtime_error("expected rejection");
}
struct Counted final : blob::Source {
    std::shared_ptr<const std::string> text;
    mutable size_t bytes = 0;
    explicit Counted(std::string input) : text(std::make_shared<const std::string>(std::move(input))) {}
    void read_at(u64 pos, std::span<u8> out) const override {
        bytes += out.size();
        std::copy_n(blob::bytes(*text).data()+pos,out.size(),out.data());
    }
    std::optional<blob::ByteView> try_view(u64 pos, size_t n) const override {
        bytes += n;
        return blob::ByteView(text,blob::bytes(*text).subspan(size_t(pos),n));
    }
    blob::BlobRef ref() const { return {34,8,text->size(),blob::hash(blob::bytes(*text))}; }
};
const Splice initial{"rows",0,0,{{1,"Task"}}};

void layer_test(SharedSchema schema) {
    auto source = std::make_shared<Counted>(std::string("a\0c",3));
    blob::Reader prefix(source->ref(),source);
    EditLayer layer(schema), owned(schema);
    layer.apply({initial});
    auto original = layer.view().text_reader(1,"body");
    layer.set_text(1,"body",prefix);
    owned.apply({initial,SetField{1,"body",*source->text}});
    check(layer.hash()==owned.hash());
    check(layer.text_reader(1,"body").ref()==prefix.ref());
    std::string all = *source->text;
    for (auto n : {11,4085,8193,7,18000}) {
        auto suffix = std::string(n,char('a'+n%23));
        ChangeSet changes{AppendText{1,"body",all.size(),suffix}};
        layer.apply(changes);
        owned.apply(changes);
        all += suffix;
        check(layer.hash()==owned.hash());
        check(layer.text_size(1,"body")==all.size());
        check(layer.read_text(1,"body",3,SIZE_MAX)==all.substr(3));
    }
    auto snapshot = layer.text_reader(1,"body");
    check(!snapshot.try_view(2,2) && !snapshot.try_view(4098,2));
    auto leaf = snapshot.try_view(3+4*4096,4096).value();
    auto tail = snapshot.try_view(all.size()-3,3).value();
    check(source->bytes==0);
    check(snapshot.read(2,5)==all.substr(2,5) && source->bytes==1);
    check(snapshot.try_view(0,3)->text()==*source->text);
    rejects([&]{ layer.set_text(1,"count",prefix); });
    rejects([&]{ layer.apply({AppendText{1,"body",1,"x"}}); });
    check(layer.hash()==owned.hash());
    check(layer.snapshot()==owned.snapshot());
    layer.apply({ResetField{1,"body"}});
    check(original.materialize()=="default" && snapshot.materialize()==all && snapshot.verify());
    snapshot = {};
    check(leaf.text()==all.substr(3+4*4096,4096) && tail.text()==all.substr(all.size()-3));
}

using Owner = std::weak_ptr<const void>;
bool same(const Owner& a, const Owner& b) {
    return !a.owner_before(b) && !b.owner_before(a);
}
Owner body_owner(CheckpointWriter writer) {
    Owner result;
    writer.externalize_with_source(1,[&](const blob::Reader& reader,Owner owner,u32) {
        check(!owner.expired());
        result = owner;
        return blob::BlobRef{1,1,reader.size(),reader.ref().hash};
    });
    while (!writer.done()) writer.next(4096);
    check(!result.expired());
    return result;
}
void owner_test(SharedSchema schema) {
    Publisher pub(schema,7,1,4096);
    pub.publish({initial,SetField{1,"body",std::string(4096,'a')}},1);
    auto before = body_owner(pub.begin_checkpoint());
    u64 cursor = 1;
    for (auto n : {1,1,4094,4096,11}) {
        pub.publish({SetField{1,"count",i64(n)}},++cursor);
        check(same(before,body_owner(pub.begin_checkpoint())));
        auto size = pub.view().text_size(1,"body");
        pub.publish({AppendText{1,"body",size,std::string(n,'z')}},++cursor);
        auto next = body_owner(pub.begin_checkpoint());
        check(!same(before,next));
        before = next;
    }
    pub.publish({SetField{1,"body",std::string(12288,'b')+std::string(11,'z')}},++cursor);
    check(!same(before,body_owner(pub.begin_checkpoint())));
}
void checkpoint_test(SharedSchema schema) {
    auto source = std::make_shared<Counted>(std::string(1024*1024+3,'p'));
    auto ref = source->ref();
    Publisher pub(schema,7,1,4096);
    pub.publish({initial,SetField{1,"count",i64(9)},SetField{1,"body",*source->text}},1);
    auto writer = pub.begin_checkpoint();
    size_t writes = 0;
    writer.externalize(512,[&](const blob::Reader& body) {
        ++writes;
        check(body.verify() && body.ref().hash==ref.hash);
        return ref;
    });
    constexpr size_t budget = 101;
    const auto estimated = writer.estimated_bytes(budget);
    check(!writes && estimated<4096);
    std::vector<Packet> packets;
    size_t total = 0;
    while (!writer.done()) {
        packets.push_back(writer.next(budget));
        total += packets.back().size();
    }
    check(total==estimated && writes==1);
    Replica dst(schema,7);
    CheckpointReader reject(dst), limited(dst,{4096,512}), reader(dst);
    bool wrong = true;
    size_t resolves = 0;
    auto resolve = [&](blob::BlobRef received) {
        check(received==ref);
        ++resolves;
        if (wrong) ++received.revision;
        return blob::Reader(received,source);
    };
    limited.resolve(resolve);
    reader.resolve(resolve);
    bool resync = false, over = false;
    for (const auto& packet : packets) {
        if (!resync) resync = reject.append(packet).reason==SyncReason::InvalidFrame;
        if (!over) over = limited.append(packet).reason==SyncReason::BudgetExceeded;
        auto result = reader.append(packet);
        if (result.reason==SyncReason::ChecksumMismatch) {
            check(wrong && !dst.ack().epoch);
            wrong = false;
            result = reader.append(packet);
        }
        check(result.delivery==Delivery::Applied);
        check(reader.append(packet).delivery==Delivery::Duplicate);
    }
    check(resync && over && resolves==2 && !wrong);
    check(reader.finish(dst).delivery==Delivery::Applied && dst.ack()==pub.head());
    std::weak_ptr<const void> identity;
    for (int i=0; i<2; ++i) {
        auto again = dst.begin_checkpoint();
        again.externalize_with_source(512,[&](const blob::Reader& body, auto owner, u32 key){
            check(body.ref()==ref && key==schema->index("body"));
            if (!i) identity = owner;
            check(!identity.expired() && !identity.owner_before(owner) && !owner.owner_before(identity));
            return body.ref();
        });
        for (const auto& packet : packets) check(again.next(budget)==packet);
        check(again.done() && !source->bytes);
    }
    {
        auto broken = dst.begin_checkpoint();
        broken.externalize(512,[](const blob::Reader&){return blob::BlobRef{};});
        rejects([&]{ while (!broken.done()) broken.next(budget); });
    }
    check(dst.receive(pub.publish({SetField{1,"count",i64(11)}},2))==Delivery::Applied);
    check(same(identity,body_owner(dst.begin_checkpoint())));
    auto suffix = pub.publish({AppendText{1,"body",ref.size,"tail"}},3);
    check(dst.receive(suffix)==Delivery::Applied && dst.ack()==pub.head());
    check(!same(identity,body_owner(dst.begin_checkpoint())));
    check(dst.view().read_text(1,"body",ref.size)=="tail" && !source->bytes);
    check(dst.view().read_text(1,"body",ref.size-1)=="ptail" && source->bytes==1);
    auto network = dst.begin_checkpoint();
    auto expected = pub.begin_checkpoint();
    while (!network.done()) check(network.next(8192)==expected.next(8192));
    check(expected.done() && source->bytes==ref.size+1);
}
}
int main() {
    auto parsed = vsl::text::parse_text("Task : Row { count = 0, body = \"default\" }");
    check(!parsed.diags.has_errors());
    auto schema = std::make_shared<Schema>(wire::FrozenModel(parsed.model).view());
    layer_test(schema);
    owner_test(schema);
    checkpoint_test(schema);
}
