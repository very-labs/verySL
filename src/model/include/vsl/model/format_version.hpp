#pragma once

#include "vsl/model/arena.hpp"

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl {

/// Permanent 128-bit identity of a format domain (32 lowercase hex chars).
using FormatDomainGuid = std::array<u8, 16>;

struct FormatDomain {
    std::string name;
    FormatDomainGuid guid{};
    u32 version = 0;  // monotonically increasing
};

/// Registry of format domains with per-domain versions.
///
/// Why per-domain: a single global version forces every cached artifact to be
/// invalidated when any one codec changes. With per-domain versions, bumping one
/// domain invalidates only artifacts belonging to that domain, so unrelated
/// caches survive. Each domain owns a permanent GUID, so a renamed domain is
/// still detected as the same domain by an older reader.
class FormatVersionRegistry {
public:
    static FormatVersionRegistry& get();

    /// Register a domain. Fails if the name or GUID is already taken.
    bool register_domain(std::string name, const FormatDomainGuid& guid, u32 initial_version,
                         std::string* err = nullptr);

    const FormatDomain* find(std::string_view name) const;
    const FormatDomain* find_by_guid(const FormatDomainGuid& guid) const;

    /// Bump a domain version. Rejects regressions and no-ops, keeping the
    /// version monotonic so "writer newer than reader" stays detectable.
    bool bump(std::string_view name, u32 new_version, std::string* err = nullptr);

    std::vector<FormatDomain> domains() const;

    /// Signature of a single domain; stable while that domain's version is unchanged.
    /// Use it as a cache-key component to scope invalidation to one domain.
    u64 domain_signature(std::string_view name) const;

    /// Signature across all domains (invalidates everything on any bump).
    u64 signature() const;

    /// A reader can consume a writer's artifact when it knows the domain GUID
    /// and its own version is at least the writer's version.
    static bool compatible(const FormatDomain& writer, const FormatDomain& reader);

    /// Parse "0123456789abcdef0123456789abcdef" (32 hex chars) into a GUID.
    static bool parse_guid(std::string_view hex, FormatDomainGuid& out);
    static std::string format_guid(const FormatDomainGuid& guid);

private:
    FormatVersionRegistry();
    mutable std::mutex mu_;
    std::unordered_map<std::string, FormatDomain> by_name_;
};

/// Built-in domain names.
inline constexpr const char* kFormatDomainCore = "core";
inline constexpr const char* kFormatDomainText = "text";
inline constexpr const char* kFormatDomainWire = "wire";

}  // namespace vsl
