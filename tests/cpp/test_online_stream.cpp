#include "vsl/live/checkpoint.hpp"
#include "vsl/live/stream.hpp"
#include "vsl/text/parser.hpp"
#include <algorithm>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::compose;
using namespace vsl::live;

static void check(bool value) {
    if (!value) throw std::runtime_error("online invariant failed");
}
template<class E, class Fn> static void rejects(Fn fn) {
    try { fn(); } catch (const E&) { return; }
    throw std::runtime_error("unexpected success");
}
static Packet envelope(const Message& message) {
    auto header = stream_header(message);
    Packet packet(header.begin(), header.end());
    packet.insert(packet.end(), message.payload->begin(), message.payload->end());
    return packet;
}
static void transport(const SharedPacket& frame) {
    const auto stream = UINT64_MAX;
    auto packet = envelope({stream, Channel::Frame, frame});
    auto second = envelope({9, Channel::Window, frame});
    const auto length = packet.size();
    packet.insert(packet.end(), second.begin(), second.end());
    StreamDecoder decoder(frame->size());
    auto bytes = std::span<const u8>(packet);
    for (size_t i = 0; i <= length; ++i) {
        check(decoder.push(bytes.first(i)) == i);
        check(decoder.ready() == (i == length));
        check(decoder.push(bytes.subspan(i)) == length-i);
        check(decoder.push(second) == 0);
        auto m = decoder.take();
        check(m.stream == stream && m.channel == Channel::Frame && *m.payload == *frame);
        for (auto byte : second) check(decoder.push({&byte,1}) == 1);
        auto next = decoder.take();
        check(next.stream == 9 && next.channel == Channel::Window && *next.payload == *frame);
    }
    decoder.push(bytes.first(length-1));
    rejects<std::logic_error>([&]{ decoder.take(); });
    decoder.reset();
    check(decoder.push(second) == second.size());
    check(decoder.take().stream == 9);
    rejects<std::length_error>([&]{ StreamDecoder(frame->size()-1).push(bytes); });
    packet[12] = 0;
    rejects<std::invalid_argument>([&]{ decoder.push(packet); });
}
static void reconnect(SharedSchema schema, size_t budget) {
    Publisher source(schema, 3, 7, 4096);
    source.publish({Splice{"items",0,0,{{1,"Item"}}}, AppendText{1,"body",0,std::string(150000,'a')}},1);
    const Ack frozen = source.head();
    auto writer = source.begin_checkpoint();
    Replica target(schema,3);
    CheckpointReader reader(target);
    StreamDecoder wire(budget);
    auto transmit = [&](Channel channel, Packet data) {
        auto bytes = envelope({3,channel,std::make_shared<const Packet>(std::move(data))});
        auto rest = std::span<const u8>(bytes);
        while (!rest.empty()) {
            auto n = wire.push(rest.first(std::min<size_t>(251,rest.size())));
            check(n != 0);
            rest = rest.subspan(n);
        }
        auto msg = wire.take();
        check(msg.stream == 3 && msg.channel == channel);
        return msg.payload;
    };
    auto first = transmit(Channel::Checkpoint,writer.next(budget));
    check(!writer.done() && reader.append(*first).delivery == Delivery::Applied);
    auto queued = transmit(Channel::Frame,source.publish({AppendText{1,"body",150000,"b"}},2));
    while (!writer.done()) {
        auto piece = transmit(Channel::Checkpoint,writer.next(budget));
        check(reader.append(*piece).delivery == Delivery::Applied && target.ack().epoch == 0);
    }
    check(reader.finish(target).current == frozen && target.receive(*queued) == Delivery::Applied);
    auto lost = envelope({3,Channel::Frame,std::make_shared<const Packet>(source.publish({AppendText{1,"body",150001,"c"}},3))});
    wire.push(std::span<const u8>(lost).first(lost.size()-1));
    check(!wire.ready());
    wire.reset();
    auto batch = source.resume(target.ack(),{budget,1});
    check(batch.packets.size()==1 && target.receive(*transmit(Channel::Frame,*batch.packets.front()))==Delivery::Applied);
    check(target.ack()==source.head() && target.view().read_text(1,"body",150000)=="bc");
}
int main() {
    auto base = text::parse_text("Item : Row { body = \"\" }");
    auto schema = std::make_shared<Schema>(wire::FrozenModel(base.model).view());
    Publisher publisher(schema, 5, 7, 128);
    Replica replica(schema, 5);
    rejects<std::logic_error>([&]{ replica.begin_checkpoint(); });
    check(replica.receive(publisher.checkpoint()) == Delivery::Applied);
    auto initial = replica.ack();
    auto first = publisher.publish({Splice{"items",0,0,{{1,"Item"}}}}, 4);
    check(replica.receive(first) == Delivery::Applied);
    auto before = publisher.head();
    auto retained = publisher.retained_bytes();
    for (size_t size : {1, 90, 512}) {
        rejects<std::runtime_error>([&]{
            publisher.publish({AppendText{1,"body",0,std::string(size,'a')}}, 5,
                [](const Packet&, Ack) { throw std::runtime_error("storage failed"); });
        });
        check(publisher.head() == before && publisher.retained_bytes() == retained);
        check(publisher.view().text_size(1,"body") == 0);
        check(publisher.resume(initial) == std::vector<Packet>{first});
    }
    auto shared = publisher.resume(initial,{16384,1}).packets.at(0);
    Ack staged{};
    auto fragment = publisher.publish({AppendText{1,"body",0,"\xe4"},AppendText{1,"body",1,"\xb8\xad"}}, 10,
        [&](const Packet& bytes, Ack next){ check(decode_frame(bytes).target_hash == next.hash); staged = next; });
    check(staged == publisher.head());
    check(replica.receive(fragment) == Delivery::Applied && replica.receive(fragment) == Delivery::Duplicate);
    check(replica.view().read_text(1,"body",0) == "\xe4\xb8\xad");
    rejects<std::invalid_argument>([&]{ publisher.publish({AppendText{1,"body",2,"x"}},11); });
    auto writer = replica.begin_checkpoint();
    auto large = publisher.publish({AppendText{1,"body",3,std::string(150000,'x')}}, 13);
    auto final = publisher.publish({SetField{1,"body",std::string("corrected")}}, 15);
    check(replica.receive(final) == Delivery::Resync && replica.ack() == staged);
    check(replica.receive(large) == Delivery::Applied && replica.view().read_text(1,"body",150000,10) == "xxx");
    check(replica.receive(final) == Delivery::Applied && replica.view().read_text(1,"body",0) == "corrected");
    Replica copy(schema, 5);
    CheckpointReader reader(copy);
    while (!writer.done()) check(reader.append(writer.next(16384)).delivery == Delivery::Applied);
    check(reader.finish(copy).current == staged && copy.view().text_size(1,"body") == 3);
    Publisher restarted(schema, 5, 7, 0);
    restarted.restore(copy);
    check(restarted.publish({AppendText{1,"body",3,std::string(150000,'x')}},13) == large);
    rejects<std::invalid_argument>([&]{ restarted.restore(copy); });
    rejects<std::invalid_argument>([&]{ Publisher(schema,5,8,0).restore(copy); });
    check(replica.receive(publisher.publish({ResetField{1,"body"}},16)) == Delivery::Applied);
    check(replica.view().text_size(1,"body") == 0);
    transport(shared);
    for (size_t budget : {16384,49152}) reconnect(schema,budget);
}
