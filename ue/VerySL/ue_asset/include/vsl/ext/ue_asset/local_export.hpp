#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace vsl::ext::ue_asset {

namespace detail { struct LocalExportPlan; struct DestructionBody; struct PreviewArrow; }

class LocalExportReceipt {
public:
    bool restore(std::span<const u8> prepared, std::vector<u8>& out, std::string& error) const;

private:
    friend struct detail::LocalExportPlan;
    friend struct detail::DestructionBody;
    friend struct detail::PreviewArrow;
    std::string body_source, body_prepared;
    PackageImportReceipt type;
    PackageImportReceipt emitter_template;
    PackageEditReceipt data;
    std::optional<PackageEditReceipt> preview_names;
    std::size_t owner = 0;
    i32 generation = 0;
    i32 dependency = 0;
    i32 second_dependency = 0;
    i32 renderer_class = 0, renderer_material = 0, renderer_generation = 0;
    bool expression = false;
};

struct MaterialConstant {
    std::variant<float, std::array<float, 3>> value = 0.f;
    std::array<u32, 4> guid{};
    i32 editor_x = 0, editor_y = 0;
};

bool prepare_ue_material_constant(std::span<const u8> source, std::size_t editor_export, const MaterialConstant& value,
                                  std::vector<u8>& prepared, i32& expression, LocalExportReceipt& receipt,
                                  std::string& error, const PackageReadOptions& opts);

struct PlayerMappableKeySettings {
    std::string name, display_name, display_category;
};

bool prepare_ue_mapping_settings(std::span<const u8> source, std::size_t context_export, const PlayerMappableKeySettings& value,
                                 std::vector<u8>& prepared, i32& settings, LocalExportReceipt& receipt,
                                 std::string& error, const PackageReadOptions& opts);

struct AnimationNotify {
    enum class Kind { PlayMontageNotify, PlayMontageNotifyWindow, PoseSearchEvent, PoseSearchBlockTransition };
    Kind kind;
    std::size_t event_index;
    std::string event_tag;
};

bool prepare_ue_animation_notify(std::span<const u8> source, std::size_t animation_export, const AnimationNotify& value,
                                 std::vector<u8>& prepared, i32& notify, LocalExportReceipt& receipt,
                                 std::string& error, const PackageReadOptions& opts);

enum class LocalContext { InterchangeResultsContainer, PCapNamingTokensContext };

bool prepare_ue_local_context(std::span<const u8> source, std::size_t owner_export, LocalContext kind,
                              std::vector<u8>& prepared, i32& context, LocalExportReceipt& receipt,
                              std::string& error, const PackageReadOptions& opts);

bool prepare_ue_live_link_settings(std::span<const u8> source, std::size_t preset_export, std::size_t subject_index,
                                   bool rebroadcast, std::vector<u8>& prepared, i32& settings, LocalExportReceipt& receipt,
                                   std::string& error, const PackageReadOptions& opts);

bool prepare_ue_stateless_emitter(std::span<const u8> source, std::size_t system_export, float spawn_time,
                                  std::vector<u8>& prepared, i32& emitter, LocalExportReceipt& receipt,
                                  std::string& error, const PackageReadOptions& opts);

enum class MVVMDirection { SourceToDestination, DestinationToSource };

bool prepare_ue_mvvm_boolean_not(std::span<const u8> source, std::size_t view_export, std::span<const u8> view_model,
                                 MVVMDirection direction, std::vector<u8>& prepared, i32& conversion, LocalExportReceipt& receipt,
                                 std::string& error, const PackageReadOptions& opts);

bool prepare_ue_destruction_body(std::span<const u8> source, std::size_t mesh_export, const std::array<u32, 4>& guid,
                                 std::vector<u8>& prepared, i32& body, LocalExportReceipt& receipt,
                                 std::string& error, const PackageReadOptions& opts);

bool prepare_ue_texture_threshold(std::span<const u8> source, std::size_t texture_input_pin,
                                  std::vector<u8>& prepared, i32& expression, LocalExportReceipt& receipt,
                                  std::string& error, const PackageReadOptions& opts);

bool prepare_ue_preview_arrow(std::span<const u8> source, std::size_t actor_defaults, std::string_view variable,
                              const std::array<u32, 4>& guid, std::vector<u8>& prepared, i32& component,
                              LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts);

}
