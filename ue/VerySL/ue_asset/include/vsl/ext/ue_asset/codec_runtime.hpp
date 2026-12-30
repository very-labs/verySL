#pragma once

#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/model/arena.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vsl::ext::ue_asset {

using i32 = std::int32_t;

struct PackageData;
struct ExportEntry;
struct CodecVersionContext {
    i32 ue4_ver = 522;
    i32 ue5_ver = 1012;
    u32 flags = 0;
    i32 legacy_ver = -8;
    const std::vector<CustomVersionEntry>* custom_versions = nullptr;
    const PackageData* package = nullptr;
    std::optional<bool> static_permutation{};
    const ExportEntry* current_export = nullptr;

    /// Look up CustomVersion by friendly name, UE struct name, canonical GUID, or "enum:<id>".
    /// Returns -1 when absent or when no CustomVersion table is attached.
    i32 custom_version(std::string_view name_or_guid) const {
        if (!custom_versions) return -1;
        return lookup_custom_version(*custom_versions, name_or_guid);
    }
};

struct CodecWireSpec {
    std::string kind;
    std::vector<CodecWireSpec> children;
    std::vector<std::string> member_names;
};

struct CodecGuard {
    std::optional<i32> min_ue4, min_ue5, min_legacy, min_custom;
    u32 any_flags = 0;
    std::string custom, requires_custom, excludes_custom;
    std::optional<i32> before_custom;
    u32 no_flags = 0;
    bool matches(const CodecVersionContext& ctx) const;
};

struct CodecFieldSpec {
    std::string name;
    CodecWireSpec wire;
    CodecGuard when;
    std::string custom_op;
    bool plan_writable = false;
};

struct CodecSchemaSpec {
    std::string name;
    std::string target_class;
    std::vector<CodecFieldSpec> fields;
    bool object_guid_prefix = true; // Package dispatch only. Direct decode_tail gets payload bytes.
    bool exact_class_only = false;
};

struct TailReadResult {
    enum class Status { Unregistered, Rejected, Decoded, Empty, GuidOnly } status = Status::Unregistered;
    std::string target, schema, fields_vsl, error;
    std::string asset_fields_vsl;
    std::optional<bool> static_permutation{};
    CodecVersionContext context(const PackageData&, const ExportEntry&) const;
};

struct SerializationContext {
    struct Export {
        std::vector<u8> raw_tail;
        std::string property_error;
        TailReadResult tail;
    };
    std::vector<Export> exports; // Same order as PackageData::exports, including empty exports.
    std::vector<std::string> diagnostics{};
    bool keep_exports = true;

    void reset(std::size_t count) {
        diagnostics.clear();
        exports.clear();
        if (keep_exports) exports.resize(count);
    }
};

struct CodecCustomHook {
    std::function<bool(std::span<const u8> bytes, size_t& pos, const CodecVersionContext&, std::string& out_str)> decode;
    std::function<bool(std::string_view val, const CodecVersionContext&, std::vector<u8>& out_bytes)> encode;
    /// Takes precedence over decode. Return one VSL value, visible to asset readers.
    decltype(decode) decode_vsl{};
    std::function<bool(const Model&, u32 value_id, const CodecVersionContext&, std::vector<u8>&)> encode_value{};
    std::function<bool(const Model&, u32, const CodecVersionContext&, std::span<const u8>, std::vector<u8>&)> rewrite{};
};

struct CodecDirectories {
    std::vector<std::string> additions;
    std::vector<std::string> fork_overrides;
    std::vector<std::string> project_overrides;
};

class CodecRegistry {
public:
    CodecRegistry();
    bool load_schema_text(std::string_view vsl_src, std::string& err_out);
    /// Publish the entire batch only after every layer passes validation.
    bool load_directories(const CodecDirectories& dirs, std::string& error);

    void register_custom_hook(std::string op_name, CodecCustomHook hook);
    void set_super_resolver(std::function<std::string(std::string_view)> resolver);

    const CodecSchemaSpec* find_for_class(std::string_view target_class) const;
    std::vector<std::string> registered_classes() const;

    /// `tail` starts immediately after the script property block, including any UObject GUID.
    TailReadResult read_export_tail(const PackageData&, const ExportEntry&, std::span<const u8> tail, Model* model = nullptr) const;

    bool decode_tail(std::string_view target_class,
                     std::span<const u8> bytes,
                     const CodecVersionContext& ver_ctx,
                     Model& out_model,
                     std::string& err_out) const;

    bool encode_tail(std::string_view target_class,
                     const Model& model,
                     const CodecVersionContext& ver_ctx,
                     std::vector<u8>& out_bytes,
                     std::string& err_out) const;

    bool rewrite_tail(std::string_view target, std::span<const u8> original, const Model& edited,
                      const CodecVersionContext&, std::vector<u8>& result, std::string& error) const;

private:
    struct Slices;
    bool encode_fields(std::string_view, const Model&, const CodecVersionContext&, std::vector<u8>&,
                       std::string&, const Slices*) const;
    bool decode_fields(const CodecSchemaSpec&, std::span<const u8>, const CodecVersionContext&,
                       Model&, std::string& fields, std::string& error, std::string* asset_fields = nullptr,
                       Slices* slices = nullptr) const;
    std::unordered_map<std::string, CodecSchemaSpec> by_class_;
    std::unordered_map<std::string, CodecWireSpec> atoms_;
    std::unordered_set<std::string> other_names_;
    std::unordered_map<std::string, CodecCustomHook> custom_hooks_;
    std::function<std::string(std::string_view)> super_resolver_;
};

}  // namespace vsl::ext::ue_asset
