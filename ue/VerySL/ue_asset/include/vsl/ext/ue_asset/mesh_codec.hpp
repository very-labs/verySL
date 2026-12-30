#pragma once

#include "vsl/ext/ue_asset/codec_runtime.hpp"

#include <span>
#include <string_view>

namespace vsl::ext::ue_asset {

struct RealPackageLayout;

void register_mesh_codecs(CodecRegistry& registry);
bool absolute_mesh_description(std::span<const u8> tail, const CodecVersionContext& ctx);
bool mesh_tail_allows_relocation(std::string_view class_name, std::span<const u8> payload,
                                 const CodecVersionContext& ctx, const RealPackageLayout* layout = nullptr);

}
