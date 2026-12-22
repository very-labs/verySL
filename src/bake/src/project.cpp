#include <vsl/bake/project.hpp>
#include "closure.hpp"
#include <vsl/compose/composer.hpp>
#include <vsl/json/json.hpp>
#include <vsl/model/xxh3.hpp>
#include <vsl/rules/aot_bake.hpp>
#include <vsl/support/parallel.hpp>
#include <vsl/support/file_lock.hpp>
#include <vsl/text/parser.hpp>
#include <vsl/vcs/artifact.hpp>
#include <vsl/wire/pack_view.hpp>
#include <algorithm>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace vsl::bake {
namespace fs = std::filesystem;
namespace {
using J = json::Value;
using Bytes = std::vector<u8>;
using Error = std::runtime_error;

std::string read(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw Error("cannot read " + p.string());
    std::string bytes(fs::file_size(p), '\0');
    if (!f.read(bytes.data(), bytes.size()) || f.peek() != EOF) throw Error("short or changing file: " + p.string());
    return bytes;
}
void write(const fs::path& p, const auto& data) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(data.data()), data.size());
    f.close();
    if (!f) throw Error("cannot write " + p.string());
}
std::string hash(const auto& data) { return std::to_string(xxh3_64(data.data(), data.size())); }
Model parse(const std::string& name, const std::string& bytes) {
    if (fs::path(name).extension() == ".vslb")
        return wire::decode({reinterpret_cast<const u8*>(bytes.data()), bytes.size()});
    auto result = text::parse_text(bytes);
    if (result.diags.has_errors()) throw Error(name + ": " + result.diags.items.front().message);
    return std::move(result.model);
}

// Only replace a directory whose complete inventory belongs to this publisher.
struct Record { std::string fingerprint, digest; u64 size; };
using Cache = std::map<std::string, Record>;
Cache check_output(const fs::path& path, J* prior = nullptr) {
    if (fs::is_symlink(path) || fs::is_symlink(path / "manifest.json")) throw Error("symlink in publication");
    if (!fs::exists(path) || (fs::is_directory(path) && fs::is_empty(path))) return {};
    J manifest;
    std::string err;
    if (!json::parse(read(path / "manifest.json"), manifest, err) || !manifest.get("producer") ||
        manifest.get("producer")->s != "verySL" || !manifest.get("entries") ||
        manifest.get("entries")->kind != J::Kind::Array)
        throw Error("expected dedicated verySL output directory");
    std::set<std::string> owned{"manifest.json"};
    if (manifest.get("pack_hash")) owned.insert("shipping.vspk");
    Cache cache;
    for (auto& entry : manifest.get("entries")->a) {
        auto key = entry.get("path");
        if (!key || !(key->s.ends_with(".vslb") || key->s.ends_with(".vslc")) ||
            !owned.insert(key->s).second) throw Error("invalid manifest entry");
        auto fingerprint = entry.get("input_fingerprint"), digest = entry.get("hash");
        auto size = entry.get("size");
        if (fingerprint && digest && size) cache.emplace(key->s, Record{fingerprint->s,digest->s,
            size->kind == J::Kind::UInt ? size->u : static_cast<u64>(size->i)});
    }
    for (auto& file : fs::recursive_directory_iterator(path)) {
        auto key = file.path().lexically_relative(path).generic_string();
        if (file.is_symlink() || (!file.is_directory() && (!file.is_regular_file() || !owned.contains(key))))
            throw Error("unmanaged output: " + key);
    }
    if (prior) *prior = std::move(manifest);
    return cache;
}
struct Publication {
    fs::path out, stage, previous, journal;
    support::FileLock lock;
    bool staging = false;
    explicit Publication(const fs::path& dest) : out(dest), stage(fs::path(out) += ".baking"),
        previous(fs::path(out) += ".previous"), journal(fs::path(out) += ".journal"),
        lock(fs::path(out) += ".lock") {
        if (fs::is_symlink(journal) || fs::is_symlink(previous) || fs::is_symlink(stage))
            throw Error("unexpected publication symlink");
        if (fs::exists(journal)) {
            if (read(journal) != "verySL-publication-v1\n") throw Error("unknown publication journal");
            if (fs::exists(previous)) {
                check_output(previous);
                if (!fs::exists(out)) fs::rename(previous, out);
                else { check_output(out); fs::remove_all(previous); }
            }
            if (fs::exists(stage)) {
                const auto pending = stage / ".manifest.tmp";
                if (!fs::is_directory(stage)) throw Error("invalid publication stage");
                if (fs::exists(pending) && !fs::is_symlink(pending) && fs::is_regular_file(pending) &&
                    !fs::exists(stage / "manifest.json")) fs::remove(pending);
                check_output(stage);
                fs::remove_all(stage);
            }
            fs::remove(journal);
        }
        if (fs::exists(previous) || fs::exists(stage)) throw Error("occupied publication paths: " + out.string());
    }
    void begin() {
        write(journal, std::string_view("verySL-publication-v1\n"));
        if (!fs::create_directory(stage)) throw Error("cannot stage publication");
        staging = true;
    }
    ~Publication() {
        if (staging) {
            std::error_code ec;
            fs::remove_all(stage, ec);
            if (!ec && !fs::exists(previous, ec) && !ec) fs::remove(journal, ec);
        }
    }
    void publish() {
        check_output(out);
        const bool had = fs::exists(out);
        if (had) fs::rename(out, previous);
        try { fs::rename(stage, out); staging = false; }
        catch (...) { if (had) fs::rename(previous, out); throw; }
        if (had) fs::remove_all(previous);
        fs::remove(journal);
    }
};

struct Artifact {
    std::string path;
    Bytes data;
    void verify() const {
        if (path.ends_with(".vslb")) wire::VslbView::open_verified(data);
        else {
            rules::CommandStreamView view;
            std::string err;
            if (!rules::CommandStreamView::open_verified(data, view, &err)) throw Error(path + ": " + err);
        }
    }
};
struct Product {
    std::string fingerprint;
    Artifact graph, commands;
    bool reused = false;

    bool restore(const Cache& cache, const fs::path& root) {
        for (auto a : {&graph, &commands}) {
            auto it = cache.find(a->path);
            if (it == cache.end() || it->second.fingerprint != fingerprint) return false;
            try {
                auto bytes = read(root / a->path);
                if (bytes.size() != it->second.size || hash(bytes) != it->second.digest) return false;
                a->data.assign(bytes.begin(),bytes.end());
                a->verify();
            } catch (const std::exception&) { return false; }
        }
        return reused = true;
    }
};

Model flatten(const std::string& name, const ShippingBakePlan& plan,
              const std::map<std::string,std::string>& inputs, std::string& key, std::set<std::string>& reached) {
    std::vector<Model> layers;
    auto add = [&](const std::string& path, auto& self) -> void {
        if (layers.size() >= 1024) throw Error("too many layers: " + name);
        reached.insert(path);
        layers.push_back(parse(path, inputs.at(path)));
        key += ":" + hash(path) + ":" + hash(inputs.at(path));
        if (auto it = plan.layers.find(path); it != plan.layers.end())
            for (auto& child : it->second) self(child, self);
    };
    add(name, add);
    auto result = compose::compose_models(layers, {plan.variants.begin(), plan.variants.end()});
    if (!result.ok) throw Error(name + ": " + result.errors.at(0));
    return std::move(result.model);
}

void strip_metadata(Model& m, const ShippingBakePlan& plan);

void prepare_metadata(Documents& docs, const ShippingBakePlan& plan) {
    std::map<std::string, Model> tables;
    std::unordered_map<std::string, std::pair<std::string, u32>> symbols;
    for (const auto& [name, doc] : docs) {
        if (!doc.model.package_ref || doc.model.metadata_decls.empty()) continue;
        const auto prefix = doc.model.format_ref(doc.model.package_ref) + "/";
        auto& table = tables[name];
        table.replace_metadata_from(doc.model);
        for (u32 id : table.metadata_decls) {
            const auto key = table.format_ref(table.entries[id].head);
            if (key.find_first_not_of("0123456789") == std::string::npos) continue;
            if (!symbols.emplace(prefix + key, std::pair{name, id}).second)
                throw Error("duplicate metadata provider !" + prefix + key);
        }
    }
    for (auto& [name, doc] : docs) {
        auto& m = doc.model;
        std::unordered_map<std::string, u32> imports;
        for (size_t i = 1; i < m.mounts.size(); ++i) {
            const auto mount = m.mounts[i];
            if (!mount.is_ref || m.refs[mount.path].scope != RefScope::Abs) continue;
            const auto path = m.format_ref(mount.path);
            if (imports.contains(path)) continue;
            const auto found = symbols.find(path);
            if (found == symbols.end()) throw Error(name + ": unresolved metadata reference !" + path);
            const auto& [provider, id] = found->second;
            if (provider != name) doc.dependencies.push_back(provider);
            const auto& table = tables.at(provider);
            const auto& decl = table.entries[id];
            auto items = table.expanded_mounts(decl.mounts_off, decl.mounts_cnt);
            for (auto& mid : items) mid = m.clone_mount_from(table, mid);
            auto [off, cnt] = m.push_chld(items);
            EntryRec entry;
            entry.head = mount.path;
            entry.mounts_off = off;
            entry.mounts_cnt = cnt;
            imports.emplace(path, m.add_entry(entry));
        }
        m.materialize_metadata(imports);
        strip_metadata(m, plan);
    }
}

void strip_metadata(Model& m, const ShippingBakePlan& plan) {
    for (auto& e : m.entries) {
        u32 keep = 0;
        for (u32 j = 0; j < e.mounts_cnt; ++j) {
            auto id = m.chld[e.mounts_off+j];
            if (m.mounts[id].is_ref) { m.chld[e.mounts_off+keep++] = id; continue; }
            const auto mount = m.format_ref(m.mounts[id].path);
            const auto& editor = plan.strip.editor_mounts;
            if (mount == "Variant" || (mount == "Provenance" && plan.strip.provenance) ||
                std::find(editor.begin(),editor.end(),mount) != editor.end()) continue;
            m.chld[e.mounts_off+keep++] = id;
        }
        e.mounts_cnt = keep;
    }
}
} // namespace

BakeStats bake_project(const ShippingBakePlan& plan) {
    if (plan.workspace.empty() || plan.output.empty() || plan.target.empty())
        throw Error("bake requires --workspace DIR --out DIR and a nonempty target");
    auto root = fs::canonical(plan.workspace);
    // Do not create a lock in a pristine, possibly read-only source checkout.
    std::optional<support::FileLock> workspace_lock;
    const auto lock_path = root / ".vsl-workspace.lock";
    if (fs::exists(lock_path)) workspace_lock.emplace(lock_path);
    if (fs::exists(root / ".vsl-recovery")) throw Error("workspace recovery required before baking");
    auto dest = fs::weakly_canonical(fs::absolute(plan.output));
    if (dest.filename().empty()) dest = dest.parent_path();
    auto relative = root.lexically_relative(dest);
    if (fs::is_symlink(plan.output) || (!relative.empty() && *relative.begin() != ".."))
        throw Error("output must not contain the workspace or be a symlink");
    fs::create_directories(dest.parent_path());
    Publication publication(dest);
    J prior;
    const auto cache = check_output(dest, &prior);
    auto prof = profile::ProfileIndex::with_bootstrap();
    std::set<fs::path> profiles;
    std::string profile_key;
    std::vector<profile::ProfileDiag> diags;
    for (auto& p : plan.profiles) {
        profiles.insert(fs::canonical(p));
        auto bytes = read(p);
        profile_key += p.extension() == ".vslb" ? ":binary:" : ":text:";
        profile_key += hash(bytes);
        auto model = parse(p.string(), bytes);
        prof.load_model(model, diags, {.allow_bootstrap_redefine = true});
    }
    prof.validate(diags);
    if (!diags.empty()) throw Error(diags.front().code + ": " + diags.front().message);
    auto compiled = rules::CompiledRuleSet::compile(prof);
    // Bump the pipeline revision whenever baked bytes can change for identical inputs.
    std::string config = "bake-v5:" + hash(profile_key) + ":" + hash(plan.target);
    config += plan.strip.provenance ? ":strip" : ":keep";
    for (auto& mount : plan.strip.editor_mounts) config += ":m" + hash(mount);
    for (auto& [k,v] : plan.variants) config += ":" + hash(k) + ":" + hash(v);
    std::map<std::string,std::string> inputs;
    for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
        auto& p = it->path();
        if (it->is_symlink() || p == dest || (it->is_directory() && fs::exists(dest) && fs::equivalent(p,dest))) {
            it.disable_recursion_pending(); continue;
        }
        if (!profiles.contains(p) && it->is_regular_file() && (p.extension()==".vsl" || p.extension()==".vslb"))
            inputs.emplace(p.lexically_relative(root).generic_string(), read(p));
    }
    if (!workspace_lock && fs::exists(lock_path)) throw Error("workspace changed during scan, retry bake");
    workspace_lock.reset();
    std::set<std::string> overlays;
    for (auto& [base,children] : plan.layers) {
        if (!inputs.contains(base)) throw Error("missing base: " + base);
        for (auto& child : children) {
            if (!inputs.contains(child)) throw Error("missing layer: " + child);
            if (!overlays.insert(child).second) throw Error("repeated layer: " + child);
        }
    }
    // The project key covers the ordered layer graph and every source byte.
    // A hit still requires both loose assets and the pack to be intact.
    std::string snapshot = config + (plan.pack ? ":pack" : ":loose");
    for (auto& [name,bytes] : inputs) snapshot += ":i" + hash(name) + ":" + hash(bytes);
    for (auto& [name,layers] : plan.layers) {
        snapshot += ":l" + hash(name);
        for (auto& child : layers) snapshot += ":" + hash(child);
    }
    const auto project_key = hash(snapshot);
    auto unchanged = [&] {
        if (cache.empty() || cache.size() != 2 * (inputs.size() - overlays.size()) ||
            !prior.get("snapshot") || prior.get("snapshot")->s != project_key ||
            !prior.get("inventory_hash") || prior.get("inventory_hash")->s != hash(json::dump(*prior.get("entries")))) return false;
        for (auto& [name,bytes] : inputs) {
            if (overlays.contains(name)) continue;
            Product p;
            p.graph.path = fs::path(name).replace_extension(".vslb").generic_string();
            p.commands.path = fs::path(name).replace_extension(".vslc").generic_string();
            if (!cache.contains(p.graph.path)) return false;
            p.fingerprint = cache.at(p.graph.path).fingerprint;
            if (!p.restore(cache,dest)) return false;
        }
        if (plan.pack) {
            try {
                runtime::Mapping pack(dest / "shipping.vspk");
                if (!prior.get("pack_hash") || prior.get("pack_hash")->s != hash(pack.bytes())) return false;
                wire::PackView::open_verified(pack.bytes());
            } catch (const std::exception&) { return false; }
        }
        return true;
    };
    if (plan.incremental && unchanged()) return {0, cache.size()/2};
    Documents docs;
    std::map<std::string,std::string> keys;
    std::set<std::string> paths, reached;
    for (auto& [name,bytes] : inputs) {
        if (overlays.contains(name)) continue;
        auto path = fs::path(name).replace_extension(".vslb").generic_string();
        if (!paths.insert(path).second) throw Error("duplicate output: " + path);
        keys[name] = config;
        docs[name].model = flatten(name, plan, inputs, keys[name], reached);
    }
    // With at most one parent per layer, any unreached component contains a cycle.
    for (auto& name : overlays)
        if (!reached.contains(name)) throw Error("layer cycle: " + name);
    if (docs.empty()) throw Error("no input documents");
    prepare_metadata(docs, plan);
    auto order = resolve_project(docs);
    std::vector<Product> products(order.size());
    for (size_t i=0; i<order.size(); ++i) {
        auto& name = order[i];
        auto& key = keys.at(name);
        for (auto& dep : docs.at(name).dependencies) key += ":" + keys.at(dep);
        products[i].fingerprint = key = hash(key);
        products[i].graph.path = fs::path(name).replace_extension(".vslb").generic_string();
        products[i].commands.path = fs::path(name).replace_extension(".vslc").generic_string();
    }
    auto result = parallel::for_each(order.size(), plan.jobs, [&](size_t i){
        auto& product = products[i];
        if (plan.incremental && product.restore(cache, dest)) return;
        rules::AotBakeOptions opts;
        opts.compiled = &compiled;
        opts.include_index = true;
        opts.index_kind = wire::IndexKind::Hash;
        opts.target = plan.target;
        opts.strip_provenance = plan.strip.provenance;
        auto baked = rules::bake_aot_expansion(docs.at(order[i]).model, prof, opts);
        if (!baked.ok) throw Error(order[i] + ": " + baked.error);
        product.graph.data = std::move(baked.vslb_bytes);
        product.commands.data = std::move(baked.command_stream_bytes);
        product.graph.verify();
        product.commands.verify();
    });
    if (!result.ok()) throw Error(result.errors.front());
    publication.begin();
    json::Array entries;
    std::vector<vcs::PackInputFile> files;
    for (auto& product : products) for (auto a : {&product.graph, &product.commands}) {
        entries.push_back(J::object({{"path", J::string(a->path)}, {"hash", J::string(hash(a->data))},
            {"size", J::uinteger(a->data.size())}, {"input_fingerprint", J::string(product.fingerprint)}}));
        entries.back().set("format_version", J::integer(a->data[4] | (a->data[5] << 8)));
        files.push_back({a->path, std::move(a->data)});
    }
    auto manifest = J::object({{"producer", J::string("verySL")}, {"format_version", J::integer(1)},
        {"target", J::string(plan.target)}, {"profile_fingerprint", J::string(hash(profile_key))}});
    Bytes pack;
    if (plan.pack) {
        std::string err;
        if (!vcs::build_pack(files, pack, nullptr, nullptr, &err)) throw Error(err);
        auto view = wire::PackView::open_verified(pack);
        for (size_t i=0; i<files.size(); ++i) {
            auto blob = view.get(files[i].path);
            if (!std::ranges::equal(blob, files[i].data)) throw Error("pack mismatch: " + files[i].path);
            entries[i].set("offset", J::uinteger(blob.data()-pack.data()));
        }
        manifest.set("pack_hash", J::string(hash(pack)));
    }
    manifest.set("entries", J::array(std::move(entries)));
    manifest.set("snapshot", J::string(project_key));
    manifest.set("inventory_hash", J::string(hash(json::dump(*manifest.get("entries")))));
    write(publication.stage / ".manifest.tmp", json::dump(manifest,2) + "\n");
    fs::rename(publication.stage / ".manifest.tmp", publication.stage / "manifest.json");
    for (const auto& file : files) {
        auto path = publication.stage / file.path;
        if (fs::exists(path)) throw Error("output collision: " + file.path);
        write(path, file.data);
    }
    if (plan.pack) write(publication.stage / "shipping.vspk", pack);
    publication.publish();
    BakeStats stats;
    for (const auto& product : products) product.reused ? ++stats.reused : ++stats.built;
    return stats;
}
} // namespace vsl::bake
