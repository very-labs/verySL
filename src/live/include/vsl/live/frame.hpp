#pragma once
#include "vsl/compose/schema.hpp"
#include <span>
#include <stdexcept>

namespace vsl::live {
struct ChecksumError : std::invalid_argument { using std::invalid_argument::invalid_argument; };
inline constexpr size_t max_frame_bytes = 16 * 1024 * 1024;
inline constexpr size_t max_frame_items = 262144;
struct Frame {
    u64 stream = 0, epoch = 0, base = 0, revision = 0, cursor = 0;
    u64 base_hash = 0, target_hash = 0;
    bool snapshot = false;
    compose::ChangeSet changes;
};
std::vector<u8> encode_frame(const Frame&);
std::vector<u8> encode_frame(const Frame&, const compose::Schema&);
Frame decode_frame(std::span<const u8>);
Frame decode_frame(std::span<const u8>, const compose::Schema&);
} // namespace vsl::live
