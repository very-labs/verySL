#include "vsl/model/format_version.hpp"

#include "vsl/model/xxh3.hpp"

#include <algorithm>
#include <cstring>

namespace vsl {

namespace {

// Permanent GUIDs for the built-in domains. These must never change: an older
// reader identifies a domain by GUID, so renaming a domain is still compatible.
constexpr FormatDomainGuid kCoreGuid = {0x76, 0x73, 0x6c, 0x00, 0x00, 0x00, 0x00, 0x01,
                                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
constexpr FormatDomainGuid kTextGuid = {0x76, 0x73, 0x6c, 0x00, 0x00, 0x00, 0x00, 0x02,
                                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02};
constexpr FormatDomainGuid kWireGuid = {0x76, 0x73, 0x6c, 0x00, 0x00, 0x00, 0x00, 0x03,
                                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03};

}  // namespace

FormatVersionRegistry::FormatVersionRegistry() {
    (void)register_domain(kFormatDomainCore, kCoreGuid, 1);
    (void)register_domain(kFormatDomainText, kTextGuid, 1);
    (void)register_domain(kFormatDomainWire, kWireGuid, 1);
}

FormatVersionRegistry& FormatVersionRegistry::get() {
    static FormatVersionRegistry instance;
    return instance;
}

bool FormatVersionRegistry::register_domain(std::string name, const FormatDomainGuid& guid,
                                            u32 initial_version, std::string* err) {
    std::lock_guard<std::mutex> lk(mu_);
    if (name.empty()) {
        if (err) *err = "domain name must not be empty";
        return false;
    }
    if (by_name_.find(name) != by_name_.end()) {
        if (err) *err = "domain `" + name + "` already registered";
        return false;
    }
    for (const auto& [_, d] : by_name_) {
        if (d.guid == guid) {
            if (err) *err = "GUID already used by domain `" + d.name + "`";
            return false;
        }
    }
    FormatDomain d;
    d.name = std::move(name);
    d.guid = guid;
    d.version = initial_version;
    by_name_.emplace(d.name, std::move(d));
    return true;
}

const FormatDomain* FormatVersionRegistry::find(std::string_view name) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_name_.find(std::string(name));
    return it == by_name_.end() ? nullptr : &it->second;
}

const FormatDomain* FormatVersionRegistry::find_by_guid(const FormatDomainGuid& guid) const {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& [_, d] : by_name_) {
        if (d.guid == guid) return &d;
    }
    return nullptr;
}

bool FormatVersionRegistry::bump(std::string_view name, u32 new_version, std::string* err) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_name_.find(std::string(name));
    if (it == by_name_.end()) {
        if (err) *err = "unknown domain `" + std::string(name) + "`";
        return false;
    }
    if (new_version <= it->second.version) {
        if (err) {
            *err = "version must increase: " + std::to_string(it->second.version) + " -> " +
                   std::to_string(new_version);
        }
        return false;
    }
    it->second.version = new_version;
    return true;
}

std::vector<FormatDomain> FormatVersionRegistry::domains() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<FormatDomain> out;
    out.reserve(by_name_.size());
    for (const auto& [_, d] : by_name_) out.push_back(d);
    std::sort(out.begin(), out.end(),
              [](const FormatDomain& a, const FormatDomain& b) { return a.name < b.name; });
    return out;
}

u64 FormatVersionRegistry::domain_signature(std::string_view name) const {
    FormatDomain copy;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = by_name_.find(std::string(name));
        if (it == by_name_.end()) return 0;
        copy = it->second;
    }
    // Bind the GUID and the version together so a domain cannot be confused
    // with another domain that happens to share a version number.
    u8 buf[16 + sizeof(u32)];
    std::memcpy(buf, copy.guid.data(), 16);
    std::memcpy(buf + 16, &copy.version, sizeof(u32));
    return xxh3_64(buf, sizeof(buf), 0x46564D31ull);  // "FVM1"
}

u64 FormatVersionRegistry::signature() const {
    std::string joined;
    for (const auto& d : domains()) {
        joined += d.name;
        joined.push_back('=');
        joined += std::to_string(d.version);
        joined.push_back('\n');
    }
    return xxh3_64(joined, 0x46564D41ull);  // "FVMA"
}

bool FormatVersionRegistry::compatible(const FormatDomain& writer, const FormatDomain& reader) {
    if (writer.guid != reader.guid) return false;
    return reader.version >= writer.version;
}

bool FormatVersionRegistry::parse_guid(std::string_view hex, FormatDomainGuid& out) {
    if (hex.size() != 32) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < 16; ++i) {
        const int hi = nib(hex[i * 2]);
        const int lo = nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<u8>((hi << 4) | lo);
    }
    return true;
}

std::string FormatVersionRegistry::format_guid(const FormatDomainGuid& guid) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (u8 b : guid) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

}  // namespace vsl
