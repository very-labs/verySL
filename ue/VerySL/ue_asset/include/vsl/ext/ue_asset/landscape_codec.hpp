#pragma once

#include "vsl/ext/ue_asset/codec_runtime.hpp"

#include <cstdint>
#include <span>

namespace vsl::ext::ue_asset {

void register_landscape_codecs(CodecRegistry&);
bool landscape_collision_tail_allows_relocation(std::span<const u8> payload, const CodecVersionContext&,
                                                u64 bulk_extent = INT64_MAX, u64* contiguous_end = nullptr);

}
