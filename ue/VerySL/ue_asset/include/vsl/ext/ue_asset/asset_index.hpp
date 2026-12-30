#pragma once
#include "vsl/ext/ue_asset/package.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace vsl::ext::ue_asset {
class BootstrapRegistry;
std::string asset_object_path(const PackageData& data, i32 ref, const std::string& package = {});
enum class ReferenceKind { Import, Hard, Soft, Class, Super, Outer, Template, Redirect, Weak };
enum class Resolution { Found, External, MissingPackage, MissingObject, Invalid, Cycle };
enum class Inheritance { Yes, No, Unknown };
struct AssetReference {
    std::string source, target, field;
    ReferenceKind kind;
};
struct AssetTarget {
    std::string path;
    Resolution status;
};
struct AssetRecord {
    enum class Declaration { Class, Struct };
    static std::optional<Declaration> declaration(const PackageData&, const std::string& metaclass);
    std::map<i32, std::string> generated_classes;
    std::map<std::string, std::set<std::string>> functions, variables;
    std::set<std::string> incomplete_variables;
    std::set<std::string> objects;
    std::map<std::string, std::string> parents, redirects;
    std::vector<AssetReference> references;
    std::size_t unread_properties = 0;
    std::map<std::string, Declaration> declarations;
};
struct AssetMount {
    std::string root;
    std::filesystem::path content;
};
struct RefreshResult {
    std::size_t parsed = 0, reused = 0, removed = 0;
};
struct AssetStats {
    std::size_t objects = 0, references = 0, unread_properties = 0, redirects = 0, decoded_redirects = 0;
};

class AssetIndex {
  public:
    // Refresh replaces the complete mount set only after all inputs succeed.
    RefreshResult refresh(const std::vector<AssetMount>& mounts, bool force = false);
    std::string refresh_for_graph(const std::vector<AssetMount>& mounts, const std::filesystem::path& file,
                                  PackageData& data);
    void put(const std::string& package, const PackageData& data);
    void erase(const std::string& package);
    std::size_t size() const { return entries_.size(); }
    AssetStats stats() const;
    std::string mounted_package(const std::filesystem::path& file) const;
    const AssetRecord* find(const std::string& package) const;
    AssetTarget resolve(std::string path, const BootstrapRegistry* native = nullptr) const;
    static std::string package_of(const std::string& path);
    std::string owner(const std::string& path) const;

  private:
    struct GraphInput {
        std::filesystem::path file;
        std::string package;
        PackageData data;
    };
    friend class BlueprintAnalysis;
    using Visitor = std::function<void(const std::string&, const PackageData&)>;
    RefreshResult scan(const std::vector<AssetMount>& mounts, bool force, GraphInput* selected,
                       const Visitor& visit = {});
    struct Entry {
        std::shared_ptr<const AssetRecord> record;
        std::filesystem::path file;
        std::filesystem::file_time_type time{};
        std::uintmax_t bytes = 0;
    };
    std::map<std::string, Entry> entries_;
    std::map<std::string, std::string> external_;
    void install(const std::string& package, Entry entry);
    std::set<std::string> roots_;
    friend class AssetGraph;
};

class ClassOracle {
  public:
    explicit ClassOracle(const AssetIndex& index, const BootstrapRegistry* native = nullptr)
        : index_(index), native_(native) {}
    Inheritance is_a(std::string type, std::string base) const;

  private:
    const AssetIndex& index_;
    const BootstrapRegistry* native_;
};

// A snapshot keeps its edges valid across index refreshes.
class AssetGraph {
  public:
    explicit AssetGraph(const AssetIndex& index);
    std::vector<const AssetReference*> edges(const std::string& path, bool reverse = false) const;
    std::set<std::string> closure(const std::string& package, bool reverse = false) const;
    std::set<std::string> cycle_members(const std::string& package) const;

  private:
    AssetIndex snapshot_;
    std::map<std::string, std::vector<const AssetReference*>> incoming_;
};
} // namespace vsl::ext::ue_asset
