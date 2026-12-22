#include "vsl/bind/batch.hpp"
#include "vsl/bind/bridge.hpp"
#include "vsl/bind/keyed_list.hpp"
#include "vsl/bind/live_bridge.hpp"
#include "vsl/live/sync.hpp"
#include "vsl/text/parser.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

using vsl::i64;
using vsl::u32;
using vsl::u64;
using vsl::u8;

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct Transform {
    Vec3 location;
    float yaw = 0.0f;
};

struct StatsComponent {
    int32_t armor = 10;
    float speed = 5.0f;
    uint64_t version = 1;
};

struct Actor {
    int32_t hp = 100;
    int32_t max_hp = 100;
    float energy = 50.0f;
    bool alive = true;
    std::string name = "unit";
    Transform transform;
    std::unique_ptr<StatsComponent> stats;
    std::vector<int32_t> tags;
    int32_t render_dirty_count = 0;
    int32_t transform_dirty_count = 0;
};

struct ConfigOnly {
    float difficulty = 1.0f;
    int32_t max_players = 16;
    int32_t custom_reads = 0;
};

vsl::bind::SharedTypeLayout make_actor_layout(vsl::bind::VersionFn stats_version = {}) {
    using namespace vsl::bind;

    auto vec3_layout = TypeLayoutBuilder("Vec3")
        .add_f32("x", offsetof(Vec3, x), {.compare = ComparePolicy::Epsilon, .epsilon = 0.01})
        .add_f32("y", offsetof(Vec3, y), {.compare = ComparePolicy::Epsilon, .epsilon = 0.01})
        .add_f32("z", offsetof(Vec3, z), {.compare = ComparePolicy::Epsilon, .epsilon = 0.01})
        .build();

    auto transform_layout = TypeLayoutBuilder("Transform")
        .add_nested("location", offsetof(Transform, location), *vec3_layout)
        .add_f32("yaw", offsetof(Transform, yaw), {.compare = ComparePolicy::Epsilon, .epsilon = 0.05})
        .build();

    auto stats_layout = TypeLayoutBuilder("StatsComponent")
        .add_i32("armor", offsetof(StatsComponent, armor))
        .add_f32("speed", offsetof(StatsComponent, speed))
        .build();

    FieldCodec tags_codec;
    tags_codec.read = [](const void* root) -> Value {
        const auto* a = static_cast<const Actor*>(root);
        std::string s;
        for (size_t i = 0; i < a->tags.size(); ++i) {
            if (i > 0) s.push_back(',');
            s += std::to_string(a->tags[i]);
        }
        return Value{std::move(s)};
    };
    tags_codec.write = [](void* root, const Value& v) -> bool {
        const auto* s = std::get_if<std::string>(&v);
        if (!s) return false;
        auto* a = static_cast<Actor*>(root);
        a->tags.clear();
        size_t pos = 0;
        while (pos < s->size()) {
            size_t comma = s->find(',', pos);
            std::string part = (comma == std::string::npos) ? s->substr(pos) : s->substr(pos, comma - pos);
            if (!part.empty()) a->tags.push_back(std::stoi(part));
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        return true;
    };
    tags_codec.digest = [](const void* root) -> ShadowDigest {
        const auto* a = static_cast<const Actor*>(root);
        ShadowDigest d;
        d.size = a->tags.size() * sizeof(int32_t);
        d.hash = vsl::xxh3_64(a->tags.data(), d.size, 0x12345678ull);
        d.initialized = true;
        return d;
    };

    return TypeLayoutBuilder("Actor")
        .add_i32("hp", offsetof(Actor, hp))
        .add_i32("max_hp", offsetof(Actor, max_hp))
        .add_f32("energy", offsetof(Actor, energy), {.direction = SyncDirection::MemoryToVsl})
        .add_bool("alive", offsetof(Actor, alive))
        .add_string("name", offsetof(Actor, name))
        .add_nested("transform", offsetof(Actor, transform), *transform_layout)
        .add_nested_ptr(
            "stats",
            [](void* root) -> void* { return static_cast<Actor*>(root)->stats.get(); },
            *stats_layout,
            {},
            true,
            std::move(stats_version))
        .add_custom("tags", std::move(tags_codec))
        .build();
}

void test_unidirectional_zero_shadow_and_write_only() {
    using namespace vsl::bind;

    FieldCodec counting_codec;
    counting_codec.read = [](const void* root) -> Value {
        auto* c = const_cast<ConfigOnly*>(static_cast<const ConfigOnly*>(root));
        ++c->custom_reads;
        return Value{static_cast<double>(c->difficulty)};
    };
    counting_codec.write = [](void* root, const Value& v) -> bool {
        if (const auto* d = std::get_if<double>(&v)) {
            static_cast<ConfigOnly*>(root)->difficulty = static_cast<float>(*d);
            return true;
        }
        return false;
    };

    auto push_only_layout = TypeLayoutBuilder("ConfigOnly")
        .add_custom("difficulty", std::move(counting_codec), {.direction = SyncDirection::VslToMemory})
        .add_i32("max_players", offsetof(ConfigOnly, max_players), {.direction = SyncDirection::VslToMemory})
        .build();

    expect(push_only_layout->pull_field_count() == 0, "push-only layout has zero pull fields");
    expect(push_only_layout->push_field_count() == 2, "push-only layout has two push fields");
    expect(push_only_layout->shadow_bytes() == 0, "push-only layout allocates zero shadow bytes");

    ConfigOnly cfg;
    MemorySink sink;
    expect(sink.bind(1, push_only_layout, &cfg), "sink binds push-only layout");

    SyncDiff d;
    ObjectDiff od;
    od.object_id = 1;
    od.fields.push_back(FieldDelta{kInvalidFieldIndex, 0, "difficulty", Value{2.5}});
    od.fields.push_back(FieldDelta{kInvalidFieldIndex, 0, "max_players", Value{int64_t{32}}});
    d.objects.push_back(std::move(od));

    ApplyReport rep = sink.apply(d);
    expect(rep.fields_applied == 2, "write-only fast path applied both fields");
    expect(std::fabs(cfg.difficulty - 2.5f) < 1e-4f && cfg.max_players == 32, "values written");
    expect(cfg.custom_reads == 0, "write-only fast path skips reading old value when no hooks/inverse");

    ApplyReport rep_inv = sink.apply(d, {.record_inverse = true});
    expect(rep_inv.fields_applied == 2 && cfg.custom_reads == 1, "record_inverse reads old value on demand");

    SyncBridge bridge;
    expect(bridge.bind(1, push_only_layout, &cfg, {.direction = SyncDirection::Bidirectional}),
           "bridge binds push-only layout to sink only");
    expect(!bridge.source().has(1) && bridge.sink().has(1), "push-only object never enters MemorySource");
    expect(bridge.source().shadow_bytes_allocated() == 0, "bridge allocates zero shadow for push-only object");
}

void test_standalone_memory_source_nested_and_span() {
    using namespace vsl::bind;

    size_t resolver_calls = 0;
    auto stats_layout = TypeLayoutBuilder("Stats")
        .add_i32("armor", offsetof(StatsComponent, armor))
        .add_f32("speed", offsetof(StatsComponent, speed))
        .build();

    auto layout = TypeLayoutBuilder("ActorSpan")
        .add_i32("hp", offsetof(Actor, hp))
        .add_nested_ptr(
            "stats",
            [&](void* root) -> void* {
                ++resolver_calls;
                return static_cast<Actor*>(root)->stats.get();
            },
            *stats_layout,
            {},
            true,
            [](const void* owner) -> u64 { return static_cast<const StatsComponent*>(owner)->version; })
        .build();

    Actor a;
    a.stats = std::make_unique<StatsComponent>();
    MemorySource src;
    expect(src.bind(10, layout, &a), "source binds const actor");
    expect(src.shadow_bytes_allocated() > 0, "slab shadow allocated");

    resolver_calls = 0;
    a.stats->armor = 99;
    expect(src.poll({.tick = 1}).empty(), "unchanged SubObjectSpan version skips whole subobject");
    expect(resolver_calls == 1, "SubObjectSpan resolves pointer once per tick");

    a.stats->version = 2;
    resolver_calls = 0;
    SyncDiff diff = src.poll({.tick = 2});
    expect(diff.field_count() == 1 && diff.objects[0].fields[0].field_path == "stats.armor",
           "bumped span version emits changed field");
    expect(resolver_calls == 1, "single resolve even when scanning all fields in span");

    a.stats.reset();
    expect(src.poll({.tick = 3}).empty(), "null subobject safely skipped");
}

void test_bridge_hooks_echo_suppression_and_inverse_rollback() {
    using namespace vsl::bind;

    auto layout = make_actor_layout();
    Actor a;
    a.stats = std::make_unique<StatsComponent>();

    SyncBridge bridge;
    bridge.types().register_layout(layout);
    expect(bridge.bind(1, "Actor", &a), "bridge binds Actor");

    bridge.sink().on_pre_apply(layout->id(), make_field_id("hp"),
                               [](const FieldChangeEvent&, Value& mut_val) -> PreApplyDecision {
                                   if (const auto* hp = std::get_if<i64>(&mut_val)) {
                                       if (*hp < 0) {
                                           mut_val = Value{int64_t{0}};
                                           return PreApplyDecision::Modified;
                                       }
                                   }
                                   return PreApplyDecision::Accept;
                               });

    bridge.sink().on_field_changed(layout->id(), make_field_id("hp"),
                                   [&](const FieldChangeEvent& ev, ApplyContext& ctx) {
                                       expect(bridge.is_applying(), "is_applying true inside hook");
                                       bridge.mark_dirty(ev.object_id, "hp");
                                       auto* actor = static_cast<Actor*>(ev.instance);
                                       if (actor->hp == 0 && actor->alive) {
                                           actor->alive = false;
                                           ctx.mark_derived_dirty(ev.object_id, "alive");
                                       }
                                       ctx.invoke_action("NotifyDeath", ev.object_id, ev.new_value);
                                   });

    bridge.sink().on_prefix_changed(layout->id(), "transform",
                                    [](const PrefixChangeEvent& ev, ApplyContext&) {
                                        auto* actor = static_cast<Actor*>(ev.instance);
                                        ++actor->transform_dirty_count;
                                    });

    bridge.sink().on_object_synced(layout->id(), [](const ObjectSyncEvent& ev, ApplyContext&) {
        auto* actor = static_cast<Actor*>(ev.instance);
        ++actor->render_dirty_count;
    });

    int action_calls = 0;
    bridge.sink().register_action("NotifyDeath", [&](ObjectId, void*, const Value&, ApplyContext&) {
        ++action_calls;
    });

    SyncDiff incoming;
    ObjectDiff od;
    od.object_id = 1;
    od.fields.push_back(FieldDelta{kInvalidFieldIndex, 0, "hp", Value{int64_t{-20}}});
    od.fields.push_back(FieldDelta{kInvalidFieldIndex, 0, "transform.location.x", Value{10.0}});
    od.fields.push_back(FieldDelta{kInvalidFieldIndex, 0, "transform.location.y", Value{20.0}});
    od.fields.push_back(FieldDelta{kInvalidFieldIndex, 0, "energy", Value{99.0}});
    incoming.objects.push_back(std::move(od));

    ApplyReport rep = bridge.apply(incoming, {.record_inverse = true});
    expect(rep.fields_applied == 3 && rep.fields_skipped == 1, "MemoryToVsl field skipped on apply");
    expect(a.hp == 0 && !a.alive, "pre-apply clamp and derived alive=false applied");
    expect(a.transform_dirty_count == 1 && a.render_dirty_count == 1 && action_calls == 1,
           "prefix, object, and action hooks fired once");

    SyncDiff upward = bridge.poll({.tick = 1, .dirty_only = true});
    expect(upward.field_count() == 1 && upward.objects[0].fields[0].field_path == "alive",
           "echo suppressed for hp/transform, only derived dirty alive emitted");

    ApplyReport undo = bridge.apply(rep.inverse_diff);
    expect(undo.fields_applied == 3, "inverse_diff restores all written fields");
    expect(a.hp == 100 && std::fabs(a.transform.location.x) < 1e-4f, "original values restored");
    expect(bridge.poll({.tick = 2}).empty(), "undo produces zero echo diff");
}

void test_dormancy_backoff_priority_groups_and_observers() {
    using namespace vsl::bind;

    auto layout = TypeLayoutBuilder("Node")
        .add_i32("val", offsetof(Actor, hp))
        .add_i32("init_only", offsetof(Actor, max_hp), {.flags = FieldFlags::InitialOnly})
        .add_f32("no_poll", offsetof(Actor, energy), {.flags = FieldFlags::NoPoll})
        .build();

    Actor a1, a2;
    MemorySource src;
    expect(src.bind(1, layout, &a1,
                    {.priority = 10.0f, .auto_dormant_after_idle_polls = 2, .max_backoff_ticks = 4}),
           "bind a1");
    expect(src.bind(2, layout, &a2, {.priority = 1.0f}), "bind a2");

    const GroupId g_combat = make_group_id("combat");
    src.add_to_group(1, g_combat);
    const ObserverId obs_combat = src.create_observer({.groups = {g_combat}});
    const ObserverId obs_all = src.create_observer({});

    a1.max_hp = 200;
    a1.energy = 88.0f;
    SyncDiff d1 = src.poll({.tick = 1});
    expect(d1.field_count() == 1 && d1.objects[0].fields[0].field_path == "init_only",
           "NoPoll skipped on watch, InitialOnly emitted once");

    a1.max_hp = 300;
    expect(src.poll({.tick = 2}).empty(), "InitialOnly skipped after first emit");
    expect(src.poll({.tick = 6}).empty(), "second idle watch poll");
    expect(src.is_dormant(1), "a1 becomes dormant after idle threshold");

    src.mark_dirty(1, "no_poll");
    expect(!src.is_dormant(1), "mark_dirty wakes dormant object");
    SyncDiff d2 = src.poll({.tick = 7, .dirty_only = true});
    expect(d2.field_count() == 1 && d2.objects[0].fields[0].field_path == "no_poll",
           "NoPoll emitted on explicit mark_dirty");

    a2.hp = 55;
    SyncDiff d3 = src.poll({.tick = 8, .max_watch_objects = 1, .schedule = SchedulePolicy::Priority});
    expect(d3.empty(), "higher priority a1 scanned first under budget=1");
    SyncDiff d4 = src.poll({.tick = 9, .max_watch_objects = 1, .schedule = SchedulePolicy::Priority});
    expect(d4.field_count() == 1 && d4.objects[0].object_id == 2,
           "accumulated priority ensures a2 is scanned next without starvation");

    SyncDiff c_diff = src.drain_observer(obs_combat);
    SyncDiff all_diff = src.drain_observer(obs_all);
    expect(c_diff.objects.size() == 1 && c_diff.objects[0].object_id == 1, "group observer only sees combat");
    expect(all_diff.objects.size() == 2, "global observer sees both objects");
}

void test_soa_ecs_chunk_simd_and_apply() {
    using namespace vsl::bind;

    auto col_layout = ColumnLayoutBuilder("TransformFrag")
        .add_column("x", FieldKind::F32, {.direction = SyncDirection::Bidirectional,
                                          .compare = ComparePolicy::Epsilon,
                                          .epsilon = 0.01})
        .add_column("hp", FieldKind::I32, {.direction = SyncDirection::Bidirectional})
        .add_column("alive", FieldKind::Bool, {.direction = SyncDirection::Bidirectional})
        .add_column("tag", FieldKind::String, {.direction = SyncDirection::Bidirectional})
        .build();

    constexpr size_t N = 67;
    std::vector<ObjectId> ids(N);
    std::vector<float> xs(N, 0.0f);
    std::vector<i32> hps(N, 100);
    std::vector<u8> alive(N, 1u);
    std::vector<std::string> tags(N, "ok");
    for (size_t i = 0; i < N; ++i) ids[i] = 1000u + i;

    const ChunkId cid = make_chunk_id("chunk_0");
    auto make_const_chunk = [&](u64 ver) {
        static ConstColumnView cols[4];
        cols[0] = ConstColumnView{xs.data(), sizeof(float), FieldKind::F32};
        cols[1] = ConstColumnView{hps.data(), sizeof(i32), FieldKind::I32};
        cols[2] = ConstColumnView{alive.data(), sizeof(u8), FieldKind::Bool};
        cols[3] = ConstColumnView{tags.data(), sizeof(std::string), FieldKind::String};
        ConstChunkView cv;
        cv.chunk_id = cid;
        cv.entity_ids = ids.data();
        cv.columns = cols;
        cv.column_count = 4;
        cv.row_count = N;
        cv.chunk_version = ver;
        return cv;
    };

    SyncBridge bridge;
    expect(bridge.poll_chunk(*col_layout, make_const_chunk(1)).empty(), "initial chunk capture emits empty");

    xs[3] = 5.0f;
    expect(bridge.poll_chunk(*col_layout, make_const_chunk(1)).empty(), "unchanged chunk_version skips O(1)");
    expect(bridge.source().chunk_fast_skip_count() == 1, "chunk fast skip counted");

    xs[5] = 0.005f;
    hps[17] = 42;
    alive[66] = 0u;
    tags[17] = "boss";
    SyncDiff diff = bridge.poll_chunk(*col_layout, make_const_chunk(2));
    expect(diff.objects.size() == 3, "SIMD diff detects exact 3 changed rows and filters epsilon noise");
    expect(diff.field_count() == 4, "total 4 changed column cells across 3 entities");

    std::vector<float> dst_xs(N, 0.0f);
    std::vector<i32> dst_hps(N, 100);
    std::vector<u8> dst_alive(N, 1u);
    std::vector<std::string> dst_tags(N, "ok");
    MutableColumnView mcols[4] = {
        {dst_xs.data(), sizeof(float), FieldKind::F32},
        {dst_hps.data(), sizeof(i32), FieldKind::I32},
        {dst_alive.data(), sizeof(u8), FieldKind::Bool},
        {dst_tags.data(), sizeof(std::string), FieldKind::String},
    };
    MutableChunkView mcv{cid, ids.data(), mcols, 4, N};

    size_t chunk_hook_rows = 0;
    bridge.sink().on_chunk_synced(col_layout->id(), [&](const ChunkSyncEvent& ev) {
        chunk_hook_rows = ev.changed_rows.count();
    });

    ApplyReport rep = bridge.apply_chunk(*col_layout, mcv, diff, {.record_inverse = true});
    expect(rep.objects_touched == 3 && rep.fields_applied == 4, "chunk apply writes all 4 fields");
    expect(chunk_hook_rows == 3, "chunk post hook fired once with 3 changed rows");
    expect(std::fabs(dst_xs[3] - 5.0f) < 1e-4f && dst_hps[17] == 42 && dst_alive[66] == 0u && dst_tags[17] == "boss",
           "SoA destination memory matches");

    ApplyReport undo = bridge.apply_chunk(*col_layout, mcv, rep.inverse_diff);
    expect(undo.fields_applied == 4 && dst_hps[17] == 100 && dst_tags[17] == "ok", "chunk inverse_diff rollback");
}

void test_aos_contiguous_stride_and_custom_column_codec() {
    using namespace vsl::bind;

    struct Particle {
        float x = 0.0f;
        float y = 0.0f;
        int32_t custom_code = 0;
    };

    ColumnCodec code_codec;
    code_codec.read_row = [](const void* data, size_t row, size_t stride) -> Value {
        const auto* p = reinterpret_cast<const Particle*>(static_cast<const u8*>(data) + row * stride);
        return Value{static_cast<i64>(p->custom_code * 10)};
    };
    code_codec.write_row = [](void* data, size_t row, size_t stride, const Value& v) -> bool {
        if (const auto* i = std::get_if<i64>(&v)) {
            auto* p = reinterpret_cast<Particle*>(static_cast<u8*>(data) + row * stride);
            p->custom_code = static_cast<int32_t>(*i / 10);
            return true;
        }
        return false;
    };

    auto layout = ColumnLayoutBuilder("ParticleAoS")
        .add_column("x", FieldKind::F32, {.direction = SyncDirection::Bidirectional})
        .add_custom_column("code", std::move(code_codec), {.direction = SyncDirection::Bidirectional})
        .build();

    std::vector<ObjectId> ids = {1, 2, 3, 4};
    std::vector<Particle> particles(4);
    ConstColumnView cols[2] = {
        {&particles[0].x, sizeof(Particle), FieldKind::F32},
        {particles.data(), sizeof(Particle), FieldKind::Custom},
    };
    ConstChunkView cv{make_chunk_id("particles"), ids.data(), cols, 2, 4, std::nullopt};

    MemorySource src;
    expect(src.poll_chunk(*layout, cv).empty(), "AoS contiguous chunk captured");

    particles[2].x = 9.5f;
    particles[2].custom_code = 7;
    SyncDiff diff = src.poll_chunk(*layout, cv);
    expect(diff.objects.size() == 1 && diff.field_count() == 2, "strided AoS + custom column codec detected");

    std::vector<Particle> dst(4);
    MutableColumnView mcols[2] = {
        {&dst[0].x, sizeof(Particle), FieldKind::F32},
        {dst.data(), sizeof(Particle), FieldKind::Custom},
    };
    MutableChunkView mcv{make_chunk_id("particles"), ids.data(), mcols, 2, 4};
    MemorySink sink;
    ApplyReport rep = sink.apply_chunk(*layout, mcv, diff);
    expect(rep.fields_applied == 2 && std::fabs(dst[2].x - 9.5f) < 1e-4f && dst[2].custom_code == 7,
           "strided AoS + custom column codec applied");
}

void test_keyed_list_tracker() {
    using namespace vsl::bind;

    struct Item {
        u64 id = 0;
        u64 version = 1;
        std::string label;
    };
    struct Bag {
        u64 container_ver = 1;
        std::vector<Item> items;
    };

    auto make_adapter = []() {
        KeyedListAdapter ad;
        ad.container_version = [](const void* c) -> std::optional<u64> {
            return static_cast<const Bag*>(c)->container_ver;
        };
        ad.count = [](const void* c) -> size_t { return static_cast<const Bag*>(c)->items.size(); };
        ad.item_key = [](const void* c, size_t idx) -> std::pair<u64, u64> {
            const auto& it = static_cast<const Bag*>(c)->items[idx];
            return {it.id, it.version};
        };
        ad.read_item = [](const void* c, size_t idx) -> Value {
            return Value{static_cast<const Bag*>(c)->items[idx].label};
        };
        ad.add_item = [](void* c, u64 id, const Value& v) -> bool {
            const auto* s = std::get_if<std::string>(&v);
            if (!s) return false;
            static_cast<Bag*>(c)->items.push_back(Item{id, 1, *s});
            return true;
        };
        ad.update_item = [](void* c, u64 id, const Value& v) -> bool {
            const auto* s = std::get_if<std::string>(&v);
            if (!s) return false;
            for (auto& it : static_cast<Bag*>(c)->items) {
                if (it.id == id) {
                    it.label = *s;
                    return true;
                }
            }
            return false;
        };
        ad.remove_item = [](void* c, u64 id) -> bool {
            auto& items = static_cast<Bag*>(c)->items;
            for (auto it = items.begin(); it != items.end(); ++it) {
                if (it->id == id) {
                    items.erase(it);
                    return true;
                }
            }
            return false;
        };
        return ad;
    };

    Bag src_bag{1, {{10, 1, "sword"}, {20, 1, "shield"}}};
    Bag dst_bag = src_bag;
    KeyedListTracker src(make_adapter());
    KeyedListTracker dst(make_adapter());
    src.capture(&src_bag);
    dst.capture(&dst_bag);

    expect(src.diff_and_update(&src_bag).empty() && src.fast_skip_count() == 1, "KeyedList O(1) fast skip");

    src_bag.items.erase(src_bag.items.begin());
    src_bag.items[0].label = "tower_shield";
    src_bag.items[0].version = 2;
    src_bag.items.push_back(Item{30, 1, "potion"});
    src_bag.container_ver = 2;

    KeyedListDiff diff = src.diff_and_update(&src_bag);
    expect(diff.size() == 3, "KeyedList emits remove + change + add");

    int added = 0, removed = 0, changed = 0;
    dst.apply(&dst_bag, diff, {
        .on_added = [&](u64, const Value&) { ++added; },
        .on_removed = [&](u64) { ++removed; },
        .on_changed = [&](u64, const Value&) { ++changed; },
    });
    expect(added == 1 && removed == 1 && changed == 1 && dst_bag.items.size() == 2,
           "KeyedList apply invokes all 3 callbacks");
}

void test_live_publisher_replica_end_to_end() {
    using namespace vsl;
    using namespace vsl::bind;

    auto parsed = text::parse_text(
        "Actor : Entity {\n"
        "  hp = 100\n"
        "  name = \"init\"\n"
        "}\n");
    auto base = wire::FrozenModel(parsed.model).view();

    auto layout = TypeLayoutBuilder("Actor")
        .add_i32("hp", offsetof(Actor, hp))
        .add_string("name", offsetof(Actor, name))
        .build();

    Actor server_actor;
    server_actor.hp = 100;
    server_actor.name = "init";
    Actor client_actor;
    client_actor.hp = 100;
    client_actor.name = "init";

    MemorySource server_src;
    MemorySink client_sink;
    expect(server_src.bind(42, layout, &server_actor), "server source bind");
    expect(client_sink.bind(42, layout, &client_actor), "client sink bind");

    live::Publisher pub(base, 7, 1, 65536);
    live::Replica rep(base, 7);
    pub.publish({compose::Splice{"actors", 0, 0, {{42, "Actor"}}}}, 1);
    rep.receive(pub.checkpoint());

    server_actor.hp = 64;
    server_actor.name = "synced";
    SyncDiff diff = server_src.poll({.tick = 1});
    auto pkt = pub.publish(diff_to_change_set(diff), 2);
    rep.receive(pkt);

    ApplyReport report = sync_from_view(client_sink, rep.view(), {42});
    expect(report.fields_applied == 2 && client_actor.hp == 64 && client_actor.name == "synced",
           "unidirectional Source -> vsl_live -> Sink end-to-end sync");
}

void test_batch_coalescing_and_extensions() {
    using namespace vsl::bind;

    auto layout = make_actor_layout();
    Actor a;
    a.stats = std::make_unique<StatsComponent>();

    SyncBridge bridge;
    expect(bridge.bind(1, layout, &a), "bind actor for batch test");

    int object_synced_calls = 0;
    bridge.sink().on_object_synced(layout->id(), [&](const ObjectSyncEvent&, ApplyContext&) {
        ++object_synced_calls;
    });

    BatchDispatcher dispatcher;
    dispatcher.batch().set_field_merger(
        make_field_id("max_hp"),
        [](ObjectId, const FieldDelta& existing, const FieldDelta& incoming) -> Value {
            const i64 a_val = std::get<i64>(existing.value);
            const i64 b_val = std::get<i64>(incoming.value);
            return Value{a_val + b_val};
        });

    size_t flushed_fields = 0;
    size_t flushed_lists = 0;
    size_t after_apply_touched = 0;
    dispatcher.register_extension(BatchExtension{
        "audit",
        [](SyncDiff& d) {
            for (auto& obj : d.objects) {
                for (auto& fd : obj.fields) {
                    if (fd.field_path == "hp") {
                        if (const auto* v = std::get_if<i64>(&fd.value)) {
                            if (*v > 1000) fd.value = Value{i64{1000}};
                        }
                    }
                }
            }
        },
        [&](const SyncDiff& d, const std::vector<ListBatchEntry>& lists) {
            flushed_fields = d.field_count();
            flushed_lists = lists.size();
        },
        [&](const ApplyReport& rep) { after_apply_touched = rep.objects_touched; },
    });

    SyncDiff d1;
    d1.objects.push_back(ObjectDiff{1, layout->id(), {}, {
        {kInvalidFieldIndex, make_field_id("hp"), "hp", Value{i64{50}}},
        {kInvalidFieldIndex, make_field_id("max_hp"), "max_hp", Value{i64{10}}},
    }});
    SyncDiff d2;
    d2.objects.push_back(ObjectDiff{1, layout->id(), {}, {
        {kInvalidFieldIndex, make_field_id("hp"), "hp", Value{i64{9999}}},
        {kInvalidFieldIndex, make_field_id("max_hp"), "max_hp", Value{i64{25}}},
        {kInvalidFieldIndex, make_field_id("name"), "name", Value{std::string("batched")}},
    }});

    dispatcher.enqueue(std::move(d1));
    dispatcher.enqueue(std::move(d2));
    KeyedListDiff ldiff;
    ldiff.ops.push_back(KeyedListOp{KeyedListOpKind::Add, 1, 1, Value{std::string("item")}});
    dispatcher.enqueue_list(1, make_field_id("bag"), "bag", std::move(ldiff));

    expect(dispatcher.batch().object_count() == 1 && dispatcher.batch().field_count() == 3,
           "batch coalesces duplicate fields into 3 unique deltas");
    expect(dispatcher.batch().coalesced_count() == 2, "2 duplicate writes coalesced");

    ApplyReport rep = dispatcher.flush_to_bridge(bridge, {.record_inverse = true});
    expect(rep.fields_applied == 3 && object_synced_calls == 1,
           "batched flush applies once and fires object_synced once");
    expect(a.hp == 1000 && a.max_hp == 35 && a.name == "batched",
           "before_flush clamp, custom additive merger, and LWW all took effect");
    expect(flushed_fields == 3 && flushed_lists == 1 && after_apply_touched == 1,
           "all BatchExtension hooks observed merged batch");
    expect(dispatcher.batch().empty(), "batch cleared after flush");
    expect(dispatcher.has_extension("audit"), "has_extension finds registered extension");
    dispatcher.register_extension(BatchExtension{.name = "low", .priority = 1});
    dispatcher.register_extension(BatchExtension{.name = "high", .priority = 10});
    dispatcher.register_extension(BatchExtension{.name = "audit", .priority = 5});
    expect(dispatcher.extension_count() == 3, "register_extension replaces same-name extension");
    const auto names = dispatcher.extension_names();
    expect(names.size() == 3 && names[0] == "high" && names[1] == "audit" && names[2] == "low",
           "extensions stably sorted by descending priority");
    expect(bridge.is_bound(1), "bridge reports bound object");
    expect(dispatcher.remove_extension("audit") && !dispatcher.has_extension("audit"),
           "extension removable by name");
    dispatcher.clear_extensions();
    expect(dispatcher.extension_count() == 0, "clear_extensions removes all");
}

void run_bench() {
    using namespace vsl::bind;
    using Clock = std::chrono::steady_clock;

    constexpr size_t kAosCount = 1000;
    constexpr int kAosIters = 200;
    auto layout = make_actor_layout();
    std::vector<Actor> actors(kAosCount);
    MemorySource aos_src;
    for (size_t i = 0; i < kAosCount; ++i) {
        actors[i].stats = std::make_unique<StatsComponent>();
        aos_src.bind(i + 1, layout, &actors[i]);
    }

    volatile size_t sink_val = 0;
    auto t0 = Clock::now();
    for (int it = 0; it < kAosIters; ++it) {
        actors[it % kAosCount].transform.location.x += 1.0f;
        SyncDiff diff = aos_src.poll({.tick = static_cast<u64>(it + 1)});
        sink_val += diff.field_count();
    }
    double aos_watch_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count() / kAosIters;

    t0 = Clock::now();
    for (int it = 0; it < kAosIters; ++it) {
        const size_t idx = it % kAosCount;
        actors[idx].hp += 1;
        aos_src.mark_dirty(idx + 1, "hp");
        SyncDiff diff = aos_src.poll({.tick = static_cast<u64>(kAosIters + it + 1), .dirty_only = true});
        sink_val += diff.field_count();
    }
    double aos_dirty_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count() / kAosIters;

    constexpr size_t kSoaCount = 10000;
    constexpr int kSoaIters = 500;
    auto col_layout = ColumnLayoutBuilder("PosVel")
        .add_column("x", FieldKind::F32, {.direction = SyncDirection::MemoryToVsl,
                                          .compare = ComparePolicy::Epsilon,
                                          .epsilon = 0.01})
        .add_column("y", FieldKind::F32, {.direction = SyncDirection::MemoryToVsl,
                                          .compare = ComparePolicy::Epsilon,
                                          .epsilon = 0.01})
        .add_column("z", FieldKind::F32, {.direction = SyncDirection::MemoryToVsl,
                                          .compare = ComparePolicy::Epsilon,
                                          .epsilon = 0.01})
        .add_column("hp", FieldKind::I32, {.direction = SyncDirection::MemoryToVsl})
        .build();

    std::vector<ObjectId> ids(kSoaCount);
    std::vector<float> xs(kSoaCount, 0.0f), ys(kSoaCount, 0.0f), zs(kSoaCount, 0.0f);
    std::vector<i32> hps(kSoaCount, 100);
    for (size_t i = 0; i < kSoaCount; ++i) ids[i] = i + 1;

    ConstColumnView cols[4] = {
        {xs.data(), sizeof(float), FieldKind::F32},
        {ys.data(), sizeof(float), FieldKind::F32},
        {zs.data(), sizeof(float), FieldKind::F32},
        {hps.data(), sizeof(i32), FieldKind::I32},
    };
    ConstChunkView cv{make_chunk_id("soa_10k"), ids.data(), cols, 4, kSoaCount, std::nullopt};
    MemorySource soa_src;
    soa_src.poll_chunk(*col_layout, cv);

    t0 = Clock::now();
    for (int it = 0; it < kSoaIters; ++it) {
        xs[(it * 13) % kSoaCount] += 1.0f;
        SyncDiff diff = soa_src.poll_chunk(*col_layout, cv);
        sink_val += diff.field_count();
    }
    double soa_simd_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count() / kSoaIters;

    std::cout << std::fixed << std::setprecision(4)
              << "AoS Shadow Watch  (1k objs x 11 fields): " << aos_watch_ms << " ms/tick\n"
              << "AoS Push Dirty    (1 dirty obj / 1k):    " << aos_dirty_ms << " ms/tick\n"
              << "SoA SIMD Chunk    (10k objs x 4 cols):   " << soa_simd_ms << " ms/tick\n";
    (void)sink_val;
}

}  // namespace

int main(int argc, char** argv) {
    test_unidirectional_zero_shadow_and_write_only();
    test_standalone_memory_source_nested_and_span();
    test_bridge_hooks_echo_suppression_and_inverse_rollback();
    test_dormancy_backoff_priority_groups_and_observers();
    test_soa_ecs_chunk_simd_and_apply();
    test_aos_contiguous_stride_and_custom_column_codec();
    test_keyed_list_tracker();
    test_live_publisher_replica_end_to_end();
    test_batch_coalescing_and_extensions();

    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) {
        run_bench();
    }
    if (g_failures == 0) {
        std::printf("ALL BIND TESTS PASSED\n");
        return 0;
    }
    return 1;
}
