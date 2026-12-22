#pragma once
#include <vsl/blob/blob.hpp>
#include <cstdint>
#include <stdexcept>

namespace vsl::blob {
// The caller exclusively lends the writer until the transfer ends.
class Receiver {
public:
    Receiver(BlobRef expected, Writer& writer)
        : expected_(expected), writer_(writer), offset_(writer.size()) {
        if (offset_ > expected.size) throw std::length_error("excess prefix");
        if (offset_) {
            auto digest = writer.prefix_hash();
            if (!digest) throw std::invalid_argument("missing prefix digest");
            digest_ = *digest;
        }
        if (complete() && digest_ != expected.hash) throw std::invalid_argument("invalid prefix");
    }
    Receiver(const Receiver&) = delete;
    Receiver& operator=(const Receiver&) = delete;
    std::uint64_t offset() const noexcept { return offset_; }
    bool complete() const noexcept { return offset_ == expected_.size; }
    void append(std::uint64_t pos, Bytes chunk, std::uint64_t checksum) {
        if (closed_ || pos != offset_ || writer_.size() != offset_) throw std::logic_error("bad offset");
        if (chunk.empty() || chunk.size() > expected_.size-offset_) throw std::length_error("bad chunk length");
        if (hash(chunk) != checksum) throw std::invalid_argument("bad chunk digest");
        auto next = hash(chunk,digest_);
        if (offset_+chunk.size() == expected_.size && next != expected_.hash)
            throw std::invalid_argument("bad body digest");
        writer_.append(chunk);
        if (writer_.size() != offset_+chunk.size()) throw std::runtime_error("short write");
        offset_ += chunk.size();
        digest_ = next;
    }
    Reader finish() {
        if (closed_ || !complete() || writer_.size() != offset_) throw std::logic_error("transfer not ready");
        closed_ = true;
        auto result = writer_.finish();
        if (result.size() != offset_ || result.ref().hash != digest_) throw std::runtime_error("writer mismatch");
        return result;
    }
private:
    BlobRef expected_;
    Writer& writer_;
    std::uint64_t offset_, digest_ = seed;
    bool closed_ = false;
};
}
