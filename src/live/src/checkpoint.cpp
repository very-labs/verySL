#include "vsl/live/checkpoint.hpp"
#include <algorithm>
#include <optional>
#include <stdexcept>
#include <utility>

namespace vsl::live {
using namespace compose;
namespace {
constexpr size_t page_budget = 48 * 1024;
constexpr size_t text_payload = page_budget - CheckpointWriter::overhead - 28;
constexpr u8 end_page = 1, end_stream = 2;
void put(Packet& p, u64 value) {
    for (int i = 0; i < 8; ++i, value >>= 8) p.push_back(u8(value));
}
u64 take(std::span<const u8>& bytes) {
    u64 n = 0;
    for (int i = 0; i < 8; ++i) n |= u64(bytes[i]) << (8*i);
    bytes = bytes.subspan(8);
    return n;
}
u64 digest(std::span<const u8> bytes) {
    u64 h = 14695981039346656037ULL;
    for (auto c : bytes) h = (h ^ c) * 1099511628211ULL;
    return h;
}
}
CheckpointWriter Publisher::begin_checkpoint() const { return CheckpointWriter(layer_,head_); }
CheckpointWriter Replica::begin_checkpoint() const {
    if (!ack_.epoch) throw std::logic_error("replica has no baseline");
    return CheckpointWriter(std::make_shared<const EditLayer>(layer_), ack_);
}
size_t Publisher::checkpoint_upper_bound(size_t max_bytes) const {
    constexpr auto header = CheckpointWriter::overhead;
    if (max_bytes <= header) throw std::invalid_argument("checkpoint budget too small");
    auto budget = layer_->budget_;
    if (budget.row_names > SIZE_MAX - budget.bytes) return SIZE_MAX;
    auto records = budget.bytes + size_t(budget.row_names);
    // Each long text also splits a packed run and may end in a short page.
    auto pages = layer_->lists_.size() + 1 + 5 * (records / (page_budget - 128));
    if (pages > (SIZE_MAX - records) / 128) return SIZE_MAX;
    auto payload = records + pages * 128;
    auto full = payload / (max_bytes - header);
    if (full > (SIZE_MAX - payload) / header || pages > (SIZE_MAX - payload) / header - full) return SIZE_MAX;
    return payload + (full + pages) * header;
}
CheckpointWriter::CheckpointWriter(std::shared_ptr<const EditLayer> layer, Ack target)
    : source_(std::move(layer)), target_(target) {}

void CheckpointWriter::externalize(size_t threshold, Persist persist) {
    if (!persist) throw std::invalid_argument("missing blob writer");
    externalize_with_source(threshold,[write=std::move(persist)](const blob::Reader& reader,auto,u32) {
        return write(reader);
    });
}
void CheckpointWriter::externalize_with_source(size_t threshold, PersistWithSource persist) {
    if (!persist) throw std::invalid_argument("missing blob writer");
    externalize_fields(threshold,[write=std::move(persist)](const auto& reader,auto owner,u64,u32 key) {
        return write(reader,owner,key);
    });
    exact_owner_ = true;
}
void CheckpointWriter::externalize_fields(size_t threshold, PersistField persist) {
    if (sequence_ || !page_.empty()) throw std::logic_error("checkpoint started");
    if (!persist) throw std::invalid_argument("missing blob writer");
    exact_owner_ = false;
    threshold_ = threshold;
    persist_ = std::move(persist);
}

void CheckpointWriter::visit_fields(size_t threshold,const VisitField& visit) const {
    if (!source_ || sequence_ || !page_.empty()) throw std::logic_error("checkpoint started");
    if (!visit) throw std::invalid_argument("missing field visitor");
    for (size_t i=0;i<source_->overrides_.size();++i) {
        const auto& [id,fields] = source_->overrides_[i];
        for (const auto& [key,value] : *fields) {
            auto text = std::get_if<EditLayer::Text>(&value);
            if (text && text->size && text->size>=threshold) visit(text->reader(),text->origin(),id,key);
        }
    }
}
void CheckpointWriter::fill() {
    auto list = list_;
    auto row = row_;
    auto index = index_, field = field_;
    auto text_offset = text_offset_;
    Packet fragment;
    Frame f;
    f.snapshot = true;
    size_t estimate = 96;
    if (list != source_->lists_.size()) {
        const auto& [name, order] = source_->lists_[list];
        Splice add{name,u32(index),0,{}};
        estimate += name.size() + 32;
        while (index < order.size()) {
            auto id = order[index];
            auto type = source_->index_.find(id)->second.type->name;
            estimate += type.size() + 16;
            if (!add.insert.empty() && (estimate > page_budget ||
                name.size() > page_budget / (add.insert.size()+1))) break;
            add.insert.push_back({id,std::string(type)});
            ++index;
        }
        if (index == order.size()) { ++list; index = 0; }
        f.changes.emplace_back(std::move(add));
    } else {
        while (row != source_->overrides_.size()) {
            const auto& [id, fields] = source_->overrides_[row];
            const auto& [key, value] = (*fields)[field];
            auto name = source_->schema_->name(key);
            auto text = std::get_if<EditLayer::Text>(&value);
            auto record = name.size() + 32 + (text ? text->size : 0);
            if (!f.changes.empty() && record > page_budget-estimate) break;
            if (persist_ && text && text->size && text->size >= threshold_) {
                if (!f.changes.empty()) break;
                // An append always replaces the tail or completes a new immutable body.
                std::weak_ptr<const void> owner = text->tail ? std::weak_ptr<const void>(text->tail) :
                                                              std::weak_ptr<const void>(text->body);
                auto ref = persist_(text->reader(),exact_owner_ ? owner : text->origin(),id,key);
                if (!ref.id || !ref.revision || ref.size != text->size || ref.hash != text->hash)
                    throw std::invalid_argument("invalid persisted text reference");
                fragment = {'V','S','B',1};
                for (auto n : {id,u64(key),ref.id,ref.revision,ref.size,ref.hash}) put(fragment,n);
            } else if (text && text->size && record > page_budget-96) {
                fragment = {'V','S','T',1};
                put(fragment,id);
                put(fragment,key);
                put(fragment,text_offset);
                auto bytes = text->read(text_offset,text_payload);
                fragment.insert(fragment.end(),bytes.begin(),bytes.end());
                text_offset += bytes.size();
                if (text_offset < text->size) break;
                text_offset = 0;
            } else {
                estimate += record;
                f.changes.emplace_back(SetField{id,std::string(name),EditLayer::materialize(value)});
            }
            if (++field == fields->size()) { ++row; field = 0; }
            if (!fragment.empty() || estimate >= page_budget) break;
        }
    }
    page_ = fragment.empty() ? encode_frame(f) : std::move(fragment);
    text_offset_ = text_offset;
    list_ = list;
    row_ = row;
    index_ = index;
    field_ = field;
    offset_ = 0;
}
size_t CheckpointWriter::estimated_bytes(size_t max_bytes) const {
    auto copy = *this;
    if (copy.persist_) copy.persist_ = [](const blob::Reader& text,auto,u64,u32) {
        return blob::BlobRef{1,1,text.size(),text.ref().hash};
    };
    size_t total = 0;
    while (!copy.done()) {
        auto size = copy.next(max_bytes).size();
        if (size > SIZE_MAX - total) throw std::length_error("checkpoint length overflow");
        total += size;
    }
    return total;
}
Packet CheckpointWriter::next(size_t max_bytes) {
    if (done() || max_bytes <= overhead) throw std::invalid_argument("checkpoint exhausted or budget too small");
    if (sequence_ == UINT64_MAX) throw std::length_error("checkpoint sequence exhausted");
    if (offset_ == page_.size()) fill();
    auto n = std::min(max_bytes - overhead, page_.size() - offset_);
    bool end = offset_ + n == page_.size();
    bool last = end && list_ == source_->lists_.size() && row_ == source_->overrides_.size();
    Packet out{'V','S','C',2,u8((end ? end_page : 0) | (last ? end_stream : 0))};
    out.reserve(overhead+n);
    for (auto v : {target_.stream,target_.epoch,target_.revision,target_.cursor,target_.hash,
                   source_->schema_->hash(),source_->schema_->base_hash(),u64(sequence_),u64(offset_)}) put(out,v);
    out.insert(out.end(),page_.begin()+offset_,page_.begin()+offset_+n);
    put(out,digest(out));
    ++sequence_;
    offset_ += n;
    if (last) {
        source_.reset();
        Packet{}.swap(page_);
    }
    return out;
}

CheckpointReader::CheckpointReader(const Replica& replica, CheckpointLimits limits)
    : staged_(replica.layer_.schema()), limits_(limits), expected_(replica.ack()) {}
void CheckpointReader::resolve(Resolve resolve) {
    if (!resolve) throw std::invalid_argument("missing blob resolver");
    resolve_fields([read=std::move(resolve)](auto ref,u64,u32) { return read(ref); });
}
void CheckpointReader::resolve_fields(ResolveField resolve) {
    if (sequence_) throw std::logic_error("checkpoint started");
    if (!resolve) throw std::invalid_argument("missing blob resolver");
    resolve_ = std::move(resolve);
}
ReceiveResult CheckpointReader::append(std::span<const u8> bytes) {
    auto fail = [&](SyncReason reason) { return ReceiveResult{Delivery::Resync,reason,expected_}; };
    if (consumed_ || bytes.size() <= CheckpointWriter::overhead || bytes.size()-CheckpointWriter::overhead > max_frame_bytes ||
        bytes[0]!='V' || bytes[1]!='S' || bytes[2]!='C' || bytes[3]!=2) return fail(SyncReason::InvalidFrame);
    auto trailer = bytes.last(8);
    bytes = bytes.first(bytes.size()-8);
    const auto checksum = take(trailer);
    if (digest(bytes) != checksum) return fail(SyncReason::ChecksumMismatch);
    auto flags = bytes[4];
    if (flags != 0 && flags != end_page && flags != (end_page|end_stream)) return fail(SyncReason::InvalidFrame);
    bytes = bytes.subspan(5);
    Ack target{take(bytes),take(bytes),take(bytes),take(bytes),take(bytes)};
    if (target.stream != expected_.stream) return fail(SyncReason::WrongStream);
    if (!target.epoch || (!target.revision != !target.cursor)) return fail(SyncReason::InvalidFrame);
    if (take(bytes) != staged_.schema()->hash() || take(bytes) != staged_.schema()->base_hash())
        return fail(SyncReason::SchemaMismatch);
    if (sequence_ && target != target_) return fail(SyncReason::Diverged);
    auto sequence = take(bytes), offset = take(bytes);
    if (sequence < sequence_) {
        if (sequence != sequence_-1) return {Delivery::Stale,SyncReason::None,expected_};
        if (checksum != last_digest_ || bytes.size() != last_size_) return fail(SyncReason::ChunkConflict);
        return {Delivery::Duplicate,SyncReason::None,expected_};
    }
    if (complete_ || (offset != page_.size() && sequence == sequence_)) return fail(SyncReason::ChunkConflict);
    if (sequence != sequence_) return fail(SyncReason::MissingChunk);
    if (sequence_ == UINT64_MAX || bytes.size() > std::min(limits_.bytes,max_frame_bytes) - page_.size())
        return fail(SyncReason::BudgetExceeded);
    page_.insert(page_.end(),bytes.begin(),bytes.end());
    if (flags & end_page) {
        try {
            Frame frame;
            std::optional<blob::Reader> external;
            bool fragment = page_.size() > 28 && page_[0]=='V' && page_[1]=='S' && page_[2]=='T' && page_[3]==1;
            if (page_.size()==52 && page_[0]=='V' && page_[1]=='S' && page_[2]=='B' && page_[3]==1) {
                if (!resolve_) throw std::invalid_argument("unexpected blob reference");
                auto data = std::span<const u8>(page_).subspan(4);
                auto id = take(data), key = take(data);
                blob::BlobRef ref{take(data),take(data),take(data),take(data)};
                if (!ref.id || !ref.revision || !ref.size || key >= staged_.schema()->field_count())
                    throw std::invalid_argument("invalid blob reference");
                if (ref.size > limits_.bytes) throw std::length_error("external text limit");
                auto name = staged_.schema()->name(u32(key));
                if (staged_.descriptor(id,name).kind != ValueKind::String)
                    throw std::invalid_argument("expected text");
                external = resolve_(ref,id,u32(key));
                if (external->ref() != ref) throw ChecksumError("blob reference mismatch");
                frame.snapshot = true;
                frame.changes.emplace_back(SetField{id,std::string(name),std::string{}});
            } else if (fragment) {
                auto data = std::span<const u8>(page_).subspan(4);
                auto id = take(data), key = take(data), start = take(data);
                if (key >= staged_.schema()->field_count() || data.size() > text_payload || start % text_payload)
                    throw std::invalid_argument("invalid text page");
                auto name = std::string(staged_.schema()->name(u32(key)));
                std::string text(reinterpret_cast<const char*>(data.data()),data.size());
                frame.snapshot = true;
                if (start) frame.changes.emplace_back(AppendText{id,std::move(name),start,std::move(text)});
                else frame.changes.emplace_back(SetField{id,std::move(name),std::move(text)});
            } else frame = decode_frame(page_);
            if (!frame.snapshot || frame.stream || frame.epoch || frame.base || frame.revision || frame.cursor ||
                frame.base_hash || frame.target_hash || (frame.changes.empty() && (!(flags & end_stream) || staged_.budget_.items)))
                throw std::invalid_argument("invalid checkpoint page");
            if (frame.changes.size() > limits_.items) throw std::length_error("checkpoint item limit");
            for (const auto& op : frame.changes) {
                if (fragment || std::holds_alternative<SetField>(op)) continue;
                auto splice = std::get_if<Splice>(&op);
                if (!splice || splice->remove || splice->insert.empty() || frame.changes.size()!=1)
                    throw std::invalid_argument("invalid checkpoint operation");
                const auto list = staged_.lists_.find(splice->list);
                if (splice->start != (list ? list->second.size() : 0))
                    throw std::invalid_argument("non-append checkpoint operation");
                if (splice->insert.size() > limits_.items - staged_.budget_.items ||
                    (splice->insert.size() > 1 && splice->list.size() > page_budget / splice->insert.size()))
                    throw std::length_error("checkpoint expansion limit");
            }
            staged_.commit(frame.changes,[&](u64 hash, auto size) {
                if (size.bytes > limits_.bytes || size.items > limits_.items) throw std::length_error("checkpoint limit");
                if ((flags & end_stream) && hash != target.hash) throw ChecksumError("checkpoint state mismatch");
            },SIZE_MAX,external ? &*external : nullptr);
        } catch (const std::length_error&) {
            page_.resize(offset);
            return fail(SyncReason::BudgetExceeded);
        } catch (const ChecksumError&) {
            page_.resize(offset);
            return fail(SyncReason::ChecksumMismatch);
        } catch (const std::logic_error&) {
            page_.resize(offset);
            return fail(SyncReason::InvalidFrame);
        } catch (...) {
            page_.resize(offset);
            throw;
        }
        page_.clear();
    }
    target_ = target;
    last_size_ = bytes.size();
    last_digest_ = checksum;
    ++sequence_;
    complete_ = flags & end_stream;
    return {Delivery::Applied,SyncReason::None,expected_};
}
ReceiveResult CheckpointReader::finish(Replica& replica, bool authoritative) {
    auto now = replica.ack();
    auto fail = [&](SyncReason reason) { return ReceiveResult{Delivery::Resync,reason,now}; };
    if (consumed_ || !complete_) return fail(SyncReason::CheckpointRequired);
    if (now != expected_) return fail(SyncReason::StateChanged);
    if (replica.layer_.schema() != staged_.schema()) return fail(SyncReason::SchemaMismatch);
    if (target_ == now) return {Delivery::Duplicate,SyncReason::None,now};
    if (target_.epoch < now.epoch || (target_.epoch == now.epoch && target_.revision < now.revision))
        return {Delivery::Stale,SyncReason::None,now};
    if (target_.epoch == now.epoch && (target_.cursor < now.cursor ||
        (target_.revision == now.revision ? !authoritative : target_.cursor == now.cursor))) return fail(SyncReason::Diverged);
    replica.layer_ = std::move(staged_);
    replica.ack_ = target_;
    consumed_ = true;
    return {Delivery::Applied,SyncReason::None,target_};
}
} // namespace vsl::live
