#pragma once
#include <vsl/blob/blob.hpp>
#include <vsl/window/window.hpp>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace vsl::window {
// Feed this writer through TextReader. Discard it and restart at zero on a conflicting prefix.
class AppendWriter final : public blob::Writer {
public:
    AppendWriter(TextReference base, blob::Reader cached, TextReference target, Number max_delta)
        : prefix_(std::move(cached)), target_(target), digest_(base.hash) {
        if (base.identity != target.identity || !base.id || !base.revision || !base.bytes ||
            base.id != target.id || base.revision >= target.revision || base.bytes >= target.bytes ||
            target.bytes-base.bytes > max_delta ||
            prefix_.ref() != blob::BlobRef{base.id,base.revision,base.bytes,base.hash})
            throw std::invalid_argument("invalid cached prefix");
        suffix_ = blob::memory_writer(target.bytes-base.bytes);
    }
    Number size() const noexcept override { return prefix_.size()+suffix_->size(); }
    std::optional<Number> prefix_hash() const override { return digest_; }
    void append(blob::Bytes data) override {
        suffix_->append(data);
        digest_ = blob::hash(data,digest_);
    }
    blob::Reader finish() override {
        if (size()!=target_.bytes || digest_!=target_.hash) throw std::invalid_argument("invalid delta");
        return blob::Reader::concat({prefix_,suffix_->finish()}).identified(target_.id,target_.revision);
    }
private:
    blob::Reader prefix_;
    TextReference target_;
    Number digest_;
    std::unique_ptr<blob::Writer> suffix_;
};
}
