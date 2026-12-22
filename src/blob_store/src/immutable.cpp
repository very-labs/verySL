#include <vsl/blob/immutable.hpp>
#include <vsl/runtime/mapping.hpp>
#include "file.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>

namespace vsl::blob {
namespace {
struct Immutable final : Source {
    std::unique_ptr<disk::File> file;
    std::shared_ptr<runtime::Mapping> mapping;
    Immutable(const std::filesystem::path& path, BlobRef ref, const StoreOptions& options) {
        if (ref.size > options.max_bytes) throw std::length_error("file exceeds budget");
        if (options.mmap && ref.size && ref.size <= options.max_mapping_bytes) {
            try { mapping = std::make_shared<runtime::Mapping>(path); }
            catch (const std::filesystem::filesystem_error&) {}
        }
        if (!mapping) file = std::make_unique<disk::File>(path, disk::Mode::Read);
        if ((mapping ? mapping->bytes().size() : file->length()) != ref.size)
            throw std::runtime_error("immutable file size mismatch");
    }
    void read_at(std::uint64_t pos, std::span<std::uint8_t> out) const override {
        if (file) file->read(pos, out);
        else std::copy_n(mapping->bytes().data() + pos, out.size(), out.data());
    }
    std::optional<ByteView> try_view(std::uint64_t pos, std::size_t count) const override {
        if (!mapping) return {};
        return ByteView(mapping, mapping->bytes().subspan(static_cast<std::size_t>(pos), count));
    }
};
}
Reader open_immutable(const std::filesystem::path& path, BlobRef ref, const StoreOptions& options) {
    return {ref, std::make_shared<Immutable>(path, ref, options)};
}
}
