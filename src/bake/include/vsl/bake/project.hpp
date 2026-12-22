#pragma once
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace vsl::bake {
struct StripPolicy {
    bool provenance = true;
    std::vector<std::string> editor_mounts{"EditorOnly", "Bookkeeping"};
};
struct ShippingBakePlan {
    std::filesystem::path workspace, output;
    std::vector<std::filesystem::path> profiles;
    std::map<std::string, std::string> variants;
    // Workspace-relative base -> ordered overlays, weakest first.
    std::map<std::string, std::vector<std::string>> layers;
    std::string target = "shipping";
    std::size_t jobs = 0;
    bool incremental = true;
    bool pack = true;
    StripPolicy strip;
};
struct BakeStats { std::size_t built = 0, reused = 0; };
// Publishes a dedicated output directory after verifying all artifacts.
// Throws on invalid inputs, failed compilation, verification or publication.
BakeStats bake_project(const ShippingBakePlan& plan);
}
