#pragma once

#include <cstdint>
#include <filesystem>
#include <span>

namespace vsl::runtime {

/// Owns a read-only view of a nonempty regular file. Keep the file contents
/// stable while mapped. Borrowed spans follow ownership across moves.
class Mapping {
public:
    explicit Mapping(const std::filesystem::path& path);
    ~Mapping() noexcept;
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    Mapping(Mapping&& other) noexcept;
    Mapping& operator=(Mapping&& other) noexcept;

    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept { return view_; }

private:
    std::span<const std::uint8_t> view_;
};

}  // namespace vsl::runtime
