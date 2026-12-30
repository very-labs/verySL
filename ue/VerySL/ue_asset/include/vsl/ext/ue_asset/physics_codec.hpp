#pragma once

#include "vsl/ext/ue_asset/codec_runtime.hpp"

#include <span>
#include <string_view>

namespace vsl::ext::ue_asset {

void register_physics_codecs(CodecRegistry& registry);
bool physics_tail_allows_relocation(std::string_view class_name, std::span<const u8> payload,
                                    const CodecVersionContext& ctx);

}
