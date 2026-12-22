#pragma once
#include "vsl/live/sync.hpp"
#include <array>
#include <span>

namespace vsl::live {
enum class Channel : u8 { Frame = 1, Checkpoint = 2, Window = 3 };
struct Message {
    u64 stream;
    Channel channel;
    SharedPacket payload;
};
using StreamHeader = std::array<u8, 13>;
StreamHeader stream_header(const Message&);

// One decoder per ordered transport. Stop consuming input while a message is ready.
class StreamDecoder {
public:
    explicit StreamDecoder(size_t max_payload = max_frame_bytes) : limit_(max_payload) {}
    size_t push(std::span<const u8>);
    bool ready() const { return expected_ && data_.size() == expected_; }
    Message take();
    void reset() noexcept;
private:
    size_t limit_, filled_ = 0, expected_ = 0;
    StreamHeader header_{};
    Packet data_;
};
} // namespace vsl::live
