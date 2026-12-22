#include <vsl/storage/persistent.hpp>
#include <vsl/text/parser.hpp>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::compose;
using namespace vsl::storage;

struct Fact { u64 seq; std::string body; bool restricted; };
static void project(PersistentPublisher& out, const std::vector<Fact>& facts, bool privileged) {
    for (const auto& fact : facts) {
        if (fact.seq <= out.watermark()) continue;
        if (fact.seq != out.watermark() + 1) throw std::runtime_error("missing fact");
        if (fact.restricted && !privileged) {
            out.advance(fact.seq);
            continue;
        }
        ChangeSet edits{Splice{"rows",0,0,{{fact.seq,"Item"}}}, SetField{fact.seq,"body",fact.body}};
        auto packet = out.publish(std::move(edits), fact.seq, std::to_string(fact.seq));
        if (!privileged) {
            std::string_view bytes(reinterpret_cast<const char*>(packet.data()), packet.size());
            for (const auto& other : facts)
                if (other.restricted && bytes.find(other.body)!=bytes.npos) throw std::runtime_error("private data in frame");
        }
    }
}
int main() {
    auto model = text::parse_text("Item : Row { body = \"\" }");
    auto schema = std::make_shared<Schema>(wire::FrozenModel(model.model).view());
    const std::vector<Fact> facts{{1,"a",false},{2,"private",true},{3,"c",false},{4,"internal",true}};
    auto db = open_memory();
    live::Replica peer(schema,1);
    {
        PersistentPublisher visible(db,schema,1,1);
        project(visible, {facts.front()}, false);
        if (peer.receive(visible.checkpoint_packet())!=live::Delivery::Applied) throw std::runtime_error("initial snapshot");
        visible.checkpoint();
        project(visible, facts, false);
    }
    PersistentPublisher visible(db,schema,1,1), all(open_memory(),schema,2,1), rebuilt(open_memory(),schema,1,2);
    project(visible,facts,false);
    project(all,facts,true);
    project(rebuilt,facts,false);
    if (visible.watermark()!=4 || visible.head().cursor!=3 || visible.head().revision!=2 ||
        visible.head().hash!=rebuilt.head().hash || all.head().revision!=4 || all.head().hash==visible.head().hash)
        throw std::runtime_error("projection mismatch");
    auto suffix = visible.resume(peer.ack(), {16384,1});
    if (suffix.packets.size()!=1 || peer.receive(*suffix.packets.front())!=live::Delivery::Applied || peer.ack()!=visible.head() ||
        peer.view().ids("rows") != std::vector<u64>{3,1}) throw std::runtime_error("scope mismatch");
}
