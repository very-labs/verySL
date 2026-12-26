#include "vsl/ext/ue_asset/custom_versions.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace vsl::ext::ue_asset {

namespace {

// Well-known Unreal Engine CustomVersion GUIDs (canonical FGuid A-B-C-D order).
// Matches UE Core/CoreUObject/Engine custom version registries (UE 4.x - 5.8).
constexpr KnownCustomVersionInfo kKnownCustomVersions[] = {
    {"CoreObject", "FCoreObjectVersion", "375EC13C06E448FBB50084F0262A717E"},
    {"EditorObject", "FEditorObjectVersion", "E4B068EDF49442E9A231DA0B2E46BB41"},
    {"FrameworkObject", "FFrameworkObjectVersion", "CFFC743F43B04480939114DF171D2073"},
    {"RenderingObject", "FRenderingObjectVersion", "12F88B9F88754AFCA67CD90C383ABD29"},
    {"ReleaseObject", "FReleaseObjectVersion", "9C54D522A8264FBE9421074661B482D0"},
    {"BlueprintsObject", "FBlueprintsObjectVersion", "B0D832E41F894F0DACCF7EB736FD4AA2"},
    {"AnimObject", "FAnimObjectVersion", "AF43A65D7FD3494798733E8ED9C1BB05"},
    {"SkeletalMesh", "FSkeletalMeshCustomVersion", "D78A4A00E8584697BAA819B5487D46B4"},
    {"PhysicsObject", "FPhysicsObjectVersion", "78F01B33EBEA4F98B9B484EACCB95AA2"},
    {"SequencerObject", "FSequencerObjectVersion", "7B5AE74CD2704C10A95857980B212A5A"},
    {"MediaFrameworkObject", "FMediaFrameworkObjectVersion", "6F0ED827A60948959C91998D90180EA4"},
    {"Niagara", "FNiagaraCustomVersion", "FCF57AFA50764283B9A9E658FFA02D32"},
    {"Interchange", "FInterchangeCustomVersion", "92738C4329884D9CA39DBBE6EFF9FC00"},
    {"UE5MainStream", "FUE5MainStreamObjectVersion", "697DD581E64F41ABAA4A51ECBEB7B628"},
    {"UE5ReleaseStream", "FUE5ReleaseStreamObjectVersion", "D89B5E4224BD4D468412ACA8DF641779"},
    {"UE5SpecialProjectStream", "FUE5SpecialProjectStreamObjectVersion", "59DA5D5212324948B878597870B8E98B"},
    {"FortniteMainBranch", "FFortniteMainBranchObjectVersion", "601D1886AC644F84AA16D3DE0DEAC7D6"},
    {"FortniteReleaseBranch", "FFortniteReleaseBranchCustomObjectVersion", "E70863686B234C5884391B7016265E91"},
    {"NNEModelData", "FNNEModelDataVersion", "9513202EEBA1B279F17FE5BAAB90C3F2"},
    {"Foliage", "FFoliageCustomVersion", "430C4D197154497087699B69DF90B0E5"},
    {"MobileObject", "FMobileObjectVersion", "B02B49B5BB2044E9A30432B752E40360"},
    {"NetworkingObject", "FNetworkingObjectVersion", "A4E4105C59A149B5A7C540C4547EDFEE"},
    {"OnlineObject", "FOnlineObjectVersion", "39C831C95AE647DC9A449C173E1C8E7C"},
    {"PlatformObject", "FPlatformObjectVersion", "6631380F2D4D43E08009CF276956A95A"},
    {"VRModeObject", "FVRModeObjectVersion", "82610665107D4F548020A765611A7495"},
    {"LoadTimesObject", "FLoadTimesObjectVersion", "C2A15278BFE74AFE6C1790FF531DF755"},
    {"DestructionObject", "FDestructionObjectVersion", "174F1F0BB4C645A5B13F2EE8D0FB917D"},
    {"VerySL", "FVerySLObjectVersion", kVerySLCustomVersionGuidHex},
};

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

}  // namespace

std::string format_ue_guid_from_disk(std::span<const u8> disk_16b) {
    if (disk_16b.size() < 16) return {};
    u32 w[4] = {};
    for (int i = 0; i < 4; ++i) {
        std::memcpy(&w[i], disk_16b.data() + i * 4, 4);
    }
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%08X%08X%08X%08X", w[0], w[1], w[2], w[3]);
    return std::string(buf, 32);
}

std::string normalize_ue_guid(std::string_view guid_str) {
    std::string hex;
    hex.reserve(32);
    for (char c : guid_str) {
        if (c == '-' || c == '{' || c == '}' || std::isspace(static_cast<unsigned char>(c))) {
            continue;
        }
        int v = hex_val(c);
        if (v < 0) return {};
        hex.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    if (hex.size() != 32) return {};
    return hex;
}

bool parse_ue_guid_to_disk(std::string_view guid_str, std::array<u8, 16>& out_disk_16b) {
    std::string norm = normalize_ue_guid(guid_str);
    if (norm.size() != 32) return false;
    for (int i = 0; i < 4; ++i) {
        u32 word = 0;
        for (int j = 0; j < 8; ++j) {
            word = (word << 4) | static_cast<u32>(hex_val(norm[static_cast<size_t>(i * 8 + j)]));
        }
        std::memcpy(out_disk_16b.data() + i * 4, &word, 4);
    }
    return true;
}

std::span<const KnownCustomVersionInfo> known_custom_versions() {
    return kKnownCustomVersions;
}

const KnownCustomVersionInfo* find_known_custom_version(std::string_view name_or_guid) {
    if (name_or_guid.empty()) return nullptr;
    std::string norm = normalize_ue_guid(name_or_guid);
    for (const auto& info : kKnownCustomVersions) {
        if (!norm.empty() && info.guid_hex == norm) return &info;
        if (iequals(info.short_name, name_or_guid) || iequals(info.ue_name, name_or_guid)) {
            return &info;
        }
    }
    return nullptr;
}

std::string resolve_custom_version_key(std::string_view name_or_guid) {
    if (name_or_guid.empty()) return {};
    if (name_or_guid.rfind("enum:", 0) == 0) {
        return std::string(name_or_guid);
    }
    if (const auto* known = find_known_custom_version(name_or_guid)) {
        return std::string(known->guid_hex);
    }
    return normalize_ue_guid(name_or_guid);
}

i32 lookup_custom_version(const std::vector<CustomVersionEntry>& entries,
                          std::string_view name_or_guid) {
    if (entries.empty() || name_or_guid.empty()) return -1;
    std::string target_key = resolve_custom_version_key(name_or_guid);
    for (const auto& cv : entries) {
        if (!target_key.empty() && iequals(cv.key, target_key)) {
            return cv.version;
        }
        if (!cv.friendly_name.empty() && iequals(cv.friendly_name, name_or_guid)) {
            return cv.version;
        }
    }
    return -1;
}

}  // namespace vsl::ext::ue_asset
