#pragma once

#include "vsl/ext/ue_asset/codec_runtime.hpp"

#include <cstddef>
#include <span>

namespace vsl::ext::ue_asset {

struct RealPackageLayout;

void register_sound_codecs(CodecRegistry& registry);
bool sound_tail_allows_relocation(std::span<const u8> payload, const CodecVersionContext& ctx,
                                  const RealPackageLayout* layout = nullptr, size_t file_size = 0);

}
