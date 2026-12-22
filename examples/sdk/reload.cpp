#include <vsl/vsl.hpp>
#include <cstdint>
#include <iostream>

int main() {
    using namespace vsl::sdk;
    vsl_document_api docs{};
    vsl_host_api host{};
    vsl_live_api live{};
    if (load(docs) || load(host) || load(live)) return 1;

    owner ctx(docs.context_release);
    owner first(docs.release), invalid(docs.release), next(docs.release);
    const auto a = text("Config { Limit = 16 }\n");
    const auto b = text("Config { Limit = \"invalid\" }\n");
    const auto c = text("Config { Limit = 32 }\n");
    if (docs.context_create(nullptr, ctx.put()) || docs.parse(ctx.get(), &a, first.put(), nullptr) ||
        docs.parse(ctx.get(), &b, invalid.put(), nullptr) || docs.parse(ctx.get(), &c, next.put(), nullptr)) return 2;

    const vsl_host_field field{7, text("/Config/Limit"), VSL_VALUE_INT};
    owner initial(host.release), before(host.release), after(host.release);
    owner channel(live.release);
    owner reader(live.unsubscribe);
    std::uint64_t generation{};
    if (host.bind(first.get(), &field, 1, initial.put(), nullptr) || live.create(initial.get(), channel.put()) ||
        live.subscribe(channel.get(), reader.put()) || live.poll(reader.get(), &generation, before.put())) return 3;

    const auto expected = generation;
    if (live.update(channel.get(), expected, invalid.get(), &generation, nullptr) != VSL_STATUS_TYPE ||
        generation != expected) return 4;
    if (live.update(channel.get(), expected, next.get(), &generation, nullptr) ||
        live.poll(reader.get(), &generation, after.put())) return 5;
    vsl_entry_info old_value{}, new_value{};
    if (host.read(before.get(), field.slot, &old_value) || host.read(after.get(), field.slot, &new_value)) return 6;
    std::cout << "generation " << generation << ": " << old_value.int_value << " -> " << new_value.int_value << '\n';
    return generation != 2 || old_value.int_value != 16 || new_value.int_value != 32;
}
