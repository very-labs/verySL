#include <vsl/runtime/runtime.h>
#include <vsl/runtime/mapping.hpp>
#include <vsl/wire/pack_view.hpp>
#include <vsl/wire/vslb.hpp>
#include <vsl/rules/command_view.hpp>
#include <optional>
#include <cstring>

struct VslRuntime {
    vsl::runtime::Mapping file;
    std::span<const uint8_t> data;
    std::optional<vsl::wire::VslbView> graph;
    vsl::rules::CommandStreamView commands;

    VslRuntime(const char* path, const char* member)
        : file(std::u8string(path, path + std::strlen(path))), data(file.bytes()) {
        if (member) data = vsl::wire::PackView::open_verified(data).get(member);
        if (data.size() >= 4 && !std::memcmp(data.data(), "VSLB", 4))
            graph = vsl::wire::VslbView::open_verified(data);
        else if (!vsl::rules::CommandStreamView::open_verified(data, commands, nullptr))
            throw std::runtime_error("invalid runtime asset");
    }
};
extern "C" {
VslRuntime* vsl_runtime_open(const char* path, const char* member) {
    try { return path ? new VslRuntime(path, member) : nullptr; }
    catch (...) { return nullptr; }
}
void vsl_runtime_close(VslRuntime* handle) { delete handle; }
uint32_t vsl_runtime_entry_count(const VslRuntime* h) { return h && h->graph ? h->graph->entry_count() : 0; }
uint32_t vsl_runtime_find(const VslRuntime* h, const char* address, size_t length) {
    try { return h && h->graph && address ? h->graph->find_entry({address,length}) : 0; }
    catch (...) { return 0; }
}
uint32_t vsl_runtime_command_count(const VslRuntime* h) { return h ? h->commands.op_count() : 0; }
const uint8_t* vsl_runtime_bytes(const VslRuntime* h, size_t* size) {
    if (size) *size = h ? h->data.size() : 0;
    return h ? h->data.data() : nullptr;
}
}
