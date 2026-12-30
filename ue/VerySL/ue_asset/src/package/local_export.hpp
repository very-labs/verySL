#pragma once

#include "vsl/ext/ue_asset/local_export.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vsl::ext::ue_asset::detail {

struct MVVMBooleanNot {
    std::vector<u8> input, destination;
};

struct PreviewArrow {
    std::string variable;
    std::array<u32, 4> guid{};
    static constexpr auto type = "/Script/Engine.ArrowComponent";

    bool validate(const PackageData&, size_t defaults, ExportRewrite& names, std::string& error) const;
    bool prepare(std::span<const u8>, size_t defaults, std::vector<u8>&, i32&, LocalExportReceipt&, std::string&, const PackageReadOptions&) const;
    bool encode(const PackageData&, std::vector<ExportRewrite>&, std::string&) const;
    static bool detach(const PackageData&, std::vector<ExportRewrite>&, std::string&);
    static bool restore(const LocalExportReceipt&, std::span<const u8>, std::vector<u8>&, std::string&);
};

struct DestructionBody {
    static bool validate(const PackageData&, size_t owner, bool paired, i32& original);
    static bool directory(std::span<const u8>, size_t owner, size_t original, std::span<const u8> guid,
                          std::vector<u8>& out, std::string& error);
    static bool prepare(std::span<const u8> source, size_t owner, const std::array<u32, 4>& guid,
                        std::vector<u8>& prepared, i32& body, LocalExportReceipt&, std::string&, const PackageReadOptions&);
};

struct LocalExportPlan {
    std::string type;
    std::size_t owner = 0;
    i32 outer = 0;
    i32 dependency = 0;
    i32 second_dependency = 0;
    std::optional<MVVMBooleanNot> conversion;
    u32 flags = 8;
    ReferenceUse use = ReferenceUse::Game;
    bool expression = false;
    std::string name_value;
    std::vector<std::string> additional_names;
    std::vector<PropertyWriteSpec> fields;
    i32 renderer_class = 0, renderer_material = 0, emitter_template = 0;
    float spawn_time = 0;

    bool concrete(const PackageData&) const;
    bool prepare(std::span<const u8> source, std::vector<u8>& out, i32& index, LocalExportReceipt& receipt,
                 std::string& error, const PackageReadOptions& opts);
    bool encode(PackageData& pkg, std::vector<ExportRewrite>& writes, std::string& error);
    bool conversion_fields(PackageData& pkg, std::string& error);
    bool verify(const PackageData& pkg, std::string& error) const;
    bool encode_emitter(PackageData&, std::vector<ExportRewrite>&, std::string& error) const;
    bool verify_emitter(const PackageData&) const;
};

bool local_names(PackageData&, std::span<const std::string>, std::string& error);
bool edit_mvvm_conversion(const PackageData&, const ExportEntry&, TaggedProperty&, bool restoring);
bool valid_mapping_settings(const PackageData&, const ExportEntry& context, i32 index);
bool valid_subject_settings(const PackageData&, const ExportEntry& preset, std::span<const u8> subject);
bool valid_emitter_handle(const PackageData&, const ExportEntry& system, std::span<const u8> handle,
                          std::span<const std::string> added_names);

struct NotifyListChange {
    std::string before, after, asset_class;
};

bool notify_list_change(const PackageData&, const ExportEntry&, const TaggedProperty& events, std::span<const u8> replacement,
                        i32 notify, bool restoring, NotifyListChange&);
bool valid_notify_swap(const PackageData&, const ExportEntry&, const TaggedProperty& events, std::span<const u8> replacement);

}
