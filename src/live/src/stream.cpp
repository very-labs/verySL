#include "vsl/live/stream.hpp"
#include <algorithm>
#include <memory>
#include <stdexcept>
#include <utility>

namespace vsl::live {
namespace {
u64 route(const StreamHeader& bytes) {
    u64 value = 0;
    for (size_t i = 0; i < 8; ++i) value |= u64(bytes[4+i]) << (8*i);
    return value;
}
void validate(u64 stream, Channel channel, size_t n) {
    if (!stream || channel < Channel::Frame || channel > Channel::Window || !n || n > UINT32_MAX)
        throw std::invalid_argument("invalid stream envelope");
}
}
StreamHeader stream_header(const Message& m) {
    const size_t size = m.payload ? m.payload->size() : 0;
    validate(m.stream, m.channel, size);
    StreamHeader header{};
    for (size_t i = 0; i < 4; ++i) header[i] = u8(size >> (8*i));
    for (size_t i = 0; i < 8; ++i) header[4+i] = u8(m.stream >> (8*i));
    header[12] = u8(m.channel);
    return header;
}
size_t StreamDecoder::push(std::span<const u8> input) {
    if (ready()) return 0;
    const size_t n = std::min(header_.size() - filled_, input.size());
    if (n) std::copy_n(input.begin(), n, header_.begin() + filled_);
    filled_ += n;
    if (filled_ < header_.size()) return n;
    if (!expected_) {
        u32 size = 0;
        for (size_t i = 0; i < 4; ++i) size |= u32(header_[i]) << (8*i);
        try {
            validate(route(header_), Channel(header_[12]), size);
            if (size > limit_) throw std::length_error("stream message exceeds budget");
        } catch (...) {
            reset();
            throw;
        }
        expected_ = size;
    }
    input = input.subspan(n);
    const size_t body = std::min(expected_ - data_.size(), input.size());
    if (body) data_.insert(data_.end(), input.begin(), input.begin()+body);
    return n + body;
}
Message StreamDecoder::take() {
    if (!ready()) throw std::logic_error("incomplete message");
    Message out{route(header_), Channel(header_[12]), std::make_shared<const Packet>(std::move(data_))};
    reset();
    return out;
}
void StreamDecoder::reset() noexcept {
    filled_ = expected_ = 0;
    data_ = Packet{};
}
} // namespace vsl::live
