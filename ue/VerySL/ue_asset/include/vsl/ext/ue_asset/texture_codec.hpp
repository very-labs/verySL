#pragma once

#include "vsl/ext/ue_asset/codec_runtime.hpp"

#include <span>

namespace vsl::ext::ue_asset {

struct RealPackageLayout;
bool texture_tail_allows_relocation(std::span<const u8> payload, const CodecVersionContext& ctx,
                                    const RealPackageLayout* layout = nullptr);
bool absolute_texture_source(std::span<const u8> tail, const CodecVersionContext& ctx);
void register_texture_codecs(CodecRegistry& registry);

}
