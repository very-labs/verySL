#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <algorithm>
#include <limits>
#include <string_view>

namespace vsl::ext::ue_asset::bulk_range {

inline bool relative(const RealPackageLayout& layout, i64 offset, i64 size, u64 file_size = 0) {
    const auto base = layout.bulk_data_start_offset;
    if (!layout.has_bulk_data_start || offset < 0 || size < 0 || base < 0 || u64(base) < layout.total_header_size ||
        base > std::numeric_limits<i64>::max() - offset - size) return false;
    for (const auto& e : layout.exports) {
        if (e.serial_offset > u64(base) || e.serial_size > u64(base) - e.serial_offset) return false;
    }
    const auto end = u64(base + offset + size);
    return end <= (file_size ? file_size : layout.file_size) && (!layout.has_trailer || end <= layout.trailer.trailer_offset);
}

inline bool local(const RealPackageLayout& layout, std::string_view hash, i64 size, u64 file_size = 0) {
    const auto& tr = layout.trailer;
    if (!file_size) file_size = layout.file_size;
    if (!layout.has_trailer || (layout.has_payload_toc && (layout.payload_toc_offset < 0 ||
        u64(layout.payload_toc_offset) != tr.trailer_offset)) || tr.payloads_data_length < 0 ||
        tr.payload_segment_offset < tr.trailer_offset || tr.payload_segment_offset > file_size ||
        u64(tr.payloads_data_length) > file_size - tr.payload_segment_offset) return false;
    if (!size) return true;
    if (size < 0 || std::ranges::count(tr.payloads, hash, &TrailerPayloadRecord::id_hex) != 1) return false;
    const auto& p = *std::ranges::find(tr.payloads, hash, &TrailerPayloadRecord::id_hex);
    return !p.access_mode && !p.flags && p.raw_size == size && p.offset_in_file >= 0 && p.compressed_size > 0 &&
           p.compressed_size <= tr.payloads_data_length && p.offset_in_file <= tr.payloads_data_length - p.compressed_size;
}

}
