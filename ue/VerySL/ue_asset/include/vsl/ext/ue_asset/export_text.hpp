#pragma once

#include "vsl/model/arena.hpp"
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {
class BootstrapRegistry;
struct BootstrapProperty;
enum class ExportTextShape { Struct, Collection, Set, Map, Text, Object };
enum class ExportTextKind { Unknown, String, Bool, Byte, Int32, Int64, Float32, Float64, Struct, Array, Set, Map };

struct ExportTextType {
    ExportTextKind kind = ExportTextKind::Unknown;
    std::vector<ExportTextType> children;
    std::string name;
    u32 array_dim = 1;
};

ExportTextType export_text_property_type(const BootstrapProperty&, const BootstrapRegistry&);

bool decode_export_text(std::string_view original, ExportTextShape shape, std::string& vsl_value,
                        const ExportTextType* type = nullptr);
bool rewrite_export_text(std::string_view original, ExportTextShape shape, const Model& model,
                         u32 value_id, std::string& result, const ExportTextType* type = nullptr);
}
