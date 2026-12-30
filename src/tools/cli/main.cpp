#include "workspace_disk.hpp"
#include "bake_cli.hpp"
#include <vsl/model/xxh3.hpp>
#include "vsl/compose/composer.hpp"
#include "vsl/lsp/server.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/relation_index.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/profile/profile.hpp"
#include "vsl/refactor/codemod.hpp"
#include "vsl/refactor/refactor.hpp"
#include "vsl/rules/aot_bake.hpp"
#include "vsl/rules/command_stream.hpp"
#include "vsl/rules/pipeline.hpp"
#include "vsl/support/parallel.hpp"
#include "vsl/sema/abi.hpp"
#include "vsl/sema/invariant.hpp"
#include "vsl/sema/json_schema.hpp"
#include "vsl/sema/sema.hpp"
#include "vsl/vcs/temporal.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

bool read_file_bytes(const std::string& path, std::vector<vsl::u8>& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    out.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    return true;
}

bool write_file_bytes(const std::string& path, const std::vector<vsl::u8>& data) {
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return ofs.good();
}

bool load_any(const std::string& path, vsl::Model& out, std::string* err_out = nullptr,
              workspace_disk::Bytes* input = nullptr) {
    workspace_disk::Bytes local;
    auto& bytes = input ? *input : local;
    if (!read_file_bytes(path, bytes)) {
        const std::string msg = "error: cannot open " + path + "\n";
        if (err_out) *err_out = msg;
        else std::cerr << msg;
        return false;
    }
    if (vsl::wire::is_vslb(bytes)) {
        try {
            out = vsl::wire::decode(bytes, {.max_nodes = vsl::ValidateLimits::offline_max_nodes});
            return true;
        } catch (const std::exception& ex) {
            const std::string msg = "error: cannot decode " + path + ": " + ex.what() + "\n";
            if (err_out) *err_out = msg;
            else std::cerr << msg;
            return false;
        }
    }
    std::string_view sv(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    auto res = vsl::text::parse_text(sv);
    if (res.diags.has_errors()) {
        std::string msg;
        for (const auto& d : res.diags.items) {
            msg += path + ":" + std::to_string(d.line) + ":" + std::to_string(d.col) + ": " +
                   d.code + ": " + d.message + "\n";
        }
        if (err_out) *err_out = std::move(msg);
        else std::cerr << msg;
        return false;
    }
    out = std::move(res.model);
    return true;
}

bool load_profiles(const std::vector<std::string>& paths, vsl::profile::ProfileIndex& prof) {
    for (const auto& p : paths) {
        vsl::Model pm;
        if (!load_any(p, pm)) return false;
        std::vector<vsl::profile::ProfileDiag> pdiags;
        vsl::profile::LoadOptions opts;
        opts.allow_bootstrap_redefine = true;
        prof.load_model(pm, pdiags, opts);
        prof.validate(pdiags);
        if (!pdiags.empty()) {
            for (const auto& d : pdiags) {
                std::cerr << p << ": " << d.code << ": " << d.message << "\n";
            }
            return false;
        }
    }
    return true;
}

vsl::sema::EvalValue parse_cli_var_value(std::string_view val) {
    if (val == "true") return vsl::sema::EvalValue::from_bool(true);
    if (val == "false") return vsl::sema::EvalValue::from_bool(false);
    char* end = nullptr;
    std::string s(val);
    long long iv = std::strtoll(s.c_str(), &end, 10);
    if (end && *end == '\0' && !s.empty()) return vsl::sema::EvalValue::from_int(iv);
    return vsl::sema::EvalValue::from_string(std::move(s));
}

const char* edge_kind_name(vsl::sema::EdgeKind k) {
    switch (k) {
        case vsl::sema::EdgeKind::DataIn: return "in";
        case vsl::sema::EdgeKind::FlowOut: return "out";
        case vsl::sema::EdgeKind::InOut: return "inout";
        case vsl::sema::EdgeKind::Decorate: return "decorate";
    }
    return "?";
}

void print_usage() {
#ifndef VSL_VERSION_STRING
#define VSL_VERSION_STRING "0.9.0"
#endif
    std::cout << "verySL C++20 CLI (v" << VSL_VERSION_STRING << ")\n"
              << "Usage:\n"
              << "  vsl --version\n"
              << "  vsl bake --workspace DIR --out DIR [--profile P] [--variant K=V] [--layer BASE=OVER] [--target NAME] [--jobs N] [--full]\n"
              << "           [--no-pack] [--keep-provenance] [--strip-mount NAME] (profiles, layers and mounts repeatable)\n"
              << "  vsl check  [--profile P]... [--var K=V]... [--no-dangling-refs] FILE...\n"
              << "  vsl eval   [--profile P]... [--var K=V]... FILE\n"
              << "  vsl graph  [--profile P]... [--dot] FILE\n"
              << "  vsl refs   [--reverse] [--closure] [--cycles] [--meta TAG] [--path P] FILE\n"
              << "  vsl schema [--title T] [--out FILE] FILE\n"
              << "  vsl fmt    FILE [--write]\n"
              << "  vsl pack   [--full] [--index] [--hash-index] IN.vsl OUT.vslb\n"
              << "  vsl unpack IN.vslb [OUT.vsl]\n"
              << "  vsl hash   FILE\n"
              << "  vsl diff   OLD NEW [--out PATCH.vsld]\n"
              << "  vsl patch  BASE PATCH.vsld [OUT.vsl|OUT.vslb]\n"
              << "  vsl lower  [--profile P]... [--out FILE] FILE\n"
              << "  vsl bake-aot [--profile P]... [--stage r1|r2|r3|r4] [--hash-index] [--out OUT.vslb] [--cmd-out OUT.vslc] FILE\n"
              << "  vsl compose [--variant K=V]... [--no-prune-inactive] [--out FILE] LAYER1 [LAYER2...]\n"
              << "  vsl sparse-over BASE EDITED [--out FILE]\n"
              << "  vsl codemod --workspace DIR (--rename-field [Type:]Old=New | --rename-type Old=New | --rename-mount Old=New)... [--dry-run] [--backup DIR] [--journal F]\n"
              << "  vsl lsp    [--profile P]...\n"
              << "  vsl abi    BASE HEAD [--strict-values] [--quiet]\n"
              << "  vsl impact PATH [--reverse] [--path P]\n"
              << "  vsl rename FILE PATH NEW_NAME [--out FILE]\n"
              << "  vsl rename --workspace DIR PATH NEW_NAME [--dry-run] [--backup DIR] [--journal F]\n"
              << "  vsl move   --workspace DIR PATH PARENT [--doc DOC] [--dry-run] [--backup DIR] [--journal F]\n"
              << "  vsl undo   --workspace DIR --journal F [--dry-run] [--backup DIR]\n"
              << "  vsl change-type FILE PATH TYPE [--profile P]... [--out FILE]\n"
              << "  vsl extract     FILE PATH WRAPPER [--out FILE]\n"
              << "  vsl inline      FILE PATH [--out FILE]\n"
              << "  vsl change-type --workspace DIR PATH TYPE [--profile P]...\n"
              << "  vsl extract     --workspace DIR PATH WRAPPER\n"
              << "  vsl inline      --workspace DIR PATH\n";
}

}  // namespace


/// Write a model back in the format its path implies, so a .vslb document is not
/// silently rewritten as text.
workspace_disk::Bytes model_bytes(const std::string& path, const vsl::Model& m) {
    const bool binary = std::filesystem::path(path).extension() == ".vslb";
    std::vector<vsl::u8> bytes;
    if (binary) {
        bytes = vsl::wire::encode(m, true);
    } else {
        const std::string text = vsl::text::print_model(m);
        bytes.assign(text.begin(), text.end());
    }
    return bytes;
}

bool write_model_as(const std::string& path, const vsl::Model& m) {
    if (!write_file_bytes(path, model_bytes(path, m))) {
        std::cerr << "error: cannot write " << path << "\n";
        return false;
    }
    return true;
}

/// Collect the workspace documents under `dir`, .vsl and .vslb alike.
std::vector<std::string> collect_workspace_files(const std::string& dir) {
    namespace fs = std::filesystem;
    const auto root = fs::canonical(dir);
    std::vector<std::string> files;
    for (const auto& item : fs::recursive_directory_iterator(root)) {
        const auto ext = item.path().extension();
        if ((ext == ".vsl" || ext == ".vslb") && !item.is_directory())
            files.push_back(workspace_disk::document(root, item.path()).string());
    }
    std::sort(files.begin(), files.end());
    return files;
}

using workspace_disk::Inputs;
using workspace_disk::Bytes;

// Generate patches against the serialized model. Parsing the file again can
// change entry IDs compared with the in-memory result of a forward patch.
void commit_workspace(const std::vector<std::string>& changed,
                      const vsl::refactor::RefactorWorkspace& ws, const Inputs& inputs,
                      const std::string& dir, const std::string& backup,
                      const std::string& journal) {
    namespace fs = std::filesystem;
    if (changed.empty()) return;
    const auto root = fs::canonical(dir);
    workspace_disk::Transaction transaction(inputs, root);
    if (!backup.empty()) {
        const auto base = fs::weakly_canonical(fs::absolute(backup));
        if (workspace_disk::inside_workspace(base, root))
            throw std::runtime_error("--backup directory must not be inside --workspace");
        for (const auto& path : changed) {
            const auto src = workspace_disk::document(root, path);
            const auto dst = base / src.lexically_relative(root);
            if (workspace_disk::destination(dst) != dst || workspace_disk::inside_workspace(dst, root))
                throw std::runtime_error("backup path escapes backup directory: " + dst.string());
            transaction.add(dst, inputs.at(src));
        }
    }
    Bytes log{'V', 'S', 'U', '2'};
    auto length = [&](size_t n) {
        if (n > UINT32_MAX) throw std::runtime_error("journal too large");
        const auto value = static_cast<vsl::u32>(n);
        const auto offset = log.size();
        log.resize(offset + sizeof(value));
        std::memcpy(log.data() + offset, &value, sizeof(value));
    };
    bool modified = false;
    length(changed.size());
    for (const auto& path : changed) {
        const auto dst = workspace_disk::document(root, path);
        const auto* model = ws.find_document(path);
        if (!model) throw std::runtime_error("missing edited document: " + path);
        auto bytes = model_bytes(path, *model);
        if (!journal.empty()) {
            auto decode = [](const Bytes& data) {
                if (vsl::wire::is_vslb(data)) return vsl::wire::decode(data);
                auto parsed = vsl::text::parse_text({reinterpret_cast<const char*>(data.data()), data.size()});
                if (parsed.diags.has_errors()) throw std::runtime_error("journal document failed to parse");
                return std::move(parsed.model);
            };
            const auto edited = decode(bytes);
            const auto original = decode(inputs.at(dst));
            modified |= !edited.structural_equals(original);
            const auto inverse = vsl::diff_models(edited, original);
            if (!edited.structural_equals(*model) || !vsl::apply_patch(edited, inverse).structural_equals(original))
                throw std::runtime_error("journal verification failed for " + path);
            const auto patch = vsl::wire::encode_patch(inverse);
            const auto name = dst.string();
            length(name.size());
            log.insert(log.end(), name.begin(), name.end());
            // Structural hashes alone miss edits to comments and whitespace.
            const auto digest = vsl::xxh3_64(bytes.data(), bytes.size());
            const auto offset = log.size();
            log.resize(offset + sizeof(digest));
            std::memcpy(log.data() + offset, &digest, sizeof(digest));
            length(patch.size());
            log.insert(log.end(), patch.begin(), patch.end());
        }
        transaction.add(dst, std::move(bytes), true);
    }
    if (!journal.empty()) {
        if (!modified) return;
        const auto dst = workspace_disk::destination(journal);
        auto ext = dst.extension().string();
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if ((ext == ".vsl" || ext == ".vslb") && workspace_disk::inside_workspace(dst, root))
            throw std::runtime_error("journal cannot be a workspace document: " + dst.string());
        transaction.add_journal(dst, std::move(log));
    }
    transaction.commit();
    if (!journal.empty()) std::cerr << "wrote undo journal " << journal << "\n";
}

int commit_workspace_result(const vsl::refactor::RefactorPlan& plan,
                            const vsl::refactor::RefactorWorkspace& ws, const Inputs& inputs,
                            const std::string& dir, const std::string& backup,
                            const std::string& journal, bool dry_run) {
    std::vector<std::string> changed;
    for (const auto& dp : plan.documents) {
        if (dry_run) std::cout << "  " << dp.doc << ": " << dp.rewritten_refs.size() << " reference site(s)\n";
        changed.push_back(dp.doc);
    }
    if (!dry_run) commit_workspace(changed, ws, inputs, dir, backup, journal);
    return 0;
}

/// Load every workspace file in parallel and register them in deterministic order.
bool load_workspace_parallel(const std::vector<std::string>& files,
                             vsl::refactor::RefactorWorkspace& ws, Inputs& inputs) {
    std::vector<Bytes> snapshots(files.size());
    std::vector<vsl::Model> loaded(files.size());
    std::vector<std::string> diags(files.size());
    const auto parsed = vsl::parallel::for_each(
        files.size(), 0, [&](std::size_t i) {
            vsl::Model m;
            if (!load_any(files[i], m, &diags[i], &snapshots[i])) {
                throw std::runtime_error("cannot load " + files[i]);
            }
            loaded[i] = std::move(m);
        });
    if (!parsed.ok()) {
        for (const auto& d : diags) {
            if (!d.empty()) std::cerr << d;
        }
        for (const auto& err : parsed.errors) {
            std::cerr << "error: " << err << "\n";
        }
        return false;
    }
    for (std::size_t i = 0; i < files.size(); ++i) {
        inputs.emplace(files[i], std::move(snapshots[i]));
        ws.add_document(files[i], std::move(loaded[i]));
    }
    return true;
}

/// Load every workspace document, run a workspace refactor, and write back.
int run_workspace_refactor(const std::string& dir, const std::string& kind,
                           const std::string& target, const std::string& arg,
                           const vsl::profile::ProfileIndex* prof,
                           const std::string& backup_dir,
                           const std::string& journal, bool dry_run) {
    const std::vector<std::string> files = collect_workspace_files(dir);
    if (files.empty()) {
        std::cerr << "error: no .vsl/.vslb files under " << dir << "\n";
        return 1;
    }
    vsl::refactor::RefactorWorkspace ws;
    Inputs inputs;
    if (!load_workspace_parallel(files, ws, inputs)) return 1;

    vsl::refactor::RefactorRequest req;
    req.kind = kind;
    req.workspace = &ws;
    req.profile = prof;
    req.target_path = target;
    if (kind == "change-type.workspace") req.new_type = arg;
    else if (kind != "inline.workspace") req.new_name = arg;

    auto registry = vsl::refactor::builtin_registry();
    vsl::refactor::RefactorEngine eng(&registry);
    const auto plan = eng.plan(req);
    if (!plan.ok) {
        std::cerr << "error: " << plan.error << "\n";
        return 1;
    }

    std::string err;
    if (!vsl::refactor::RefactorEngine::apply_workspace(plan, ws, err)) {
        std::cerr << "error: " << err << "\n";
        return 1;
    }
    for (const auto& w : plan.warnings) std::cerr << "warning: " << w << "\n";
    std::cerr << kind << " " << plan.target_path << " -> "
              << (plan.new_path.empty() ? std::string("(removed)") : plan.new_path) << " in "
              << plan.documents.size() << " document(s)\n";

    return commit_workspace_result(plan, ws, inputs, dir, backup_dir, journal, dry_run);
}

int main(int argc, char** argv) try {
    if (argc < 2) {
        print_usage();
        return 2;
    }
    std::string cmd = argv[1];
    if (cmd == "bake") return bake_cli(argc, argv);
    std::vector<std::string> args;
    std::vector<std::string> profile_paths;
    vsl::sema::EvalContext eval_ctx;
    bool write_flag = false;
    bool dot_flag = false;
    bool full_flag = false;
    bool index_flag = false;
    bool hash_index_flag = false;
    bool strict_values_flag = false;
    bool quiet_flag = false;
    bool reverse_flag = false;
    bool dry_run_flag = false;
    bool value_delta_flag = false;
    bool no_hashes_flag = false;
    bool no_prune_inactive_flag = false;
    bool no_dangling_refs_flag = false;
    bool closure_flag = false;
    bool cycles_flag = false;
    std::unordered_map<std::string, std::string> compose_variants;
    std::vector<vsl::refactor::CodemodRule> codemod_rules;
    std::string workspace_dir;
    std::string backup_dir;
    std::string journal_path;
    std::string dest_doc;
    std::string target_path;
    std::string meta_tag;
    std::string schema_title;
    std::string out_path;
    std::string cmd_out_path;
    std::string stage_arg;

    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--write") {
            write_flag = true;
        } else if (a == "--dot") {
            dot_flag = true;
        } else if (a == "--full") {
            full_flag = true;
        } else if (a == "--index") {
            index_flag = true;
        } else if (a == "--hash-index") {
            hash_index_flag = true;
        } else if (a == "--strict-values") {
            strict_values_flag = true;
        } else if (a == "--quiet") {
            quiet_flag = true;
        } else if (a == "--reverse") {
            reverse_flag = true;
        } else if (a == "--dry-run") {
            dry_run_flag = true;
        } else if (a == "--value-delta") {
            value_delta_flag = true;
        } else if (a == "--no-hashes") {
            no_hashes_flag = true;
        } else if (a == "--no-prune-inactive") {
            no_prune_inactive_flag = true;
        } else if (a == "--no-dangling-refs") {
            no_dangling_refs_flag = true;
        } else if (a == "--closure") {
            closure_flag = true;
        } else if (a == "--cycles") {
            cycles_flag = true;
        } else if (a == "--meta") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --meta requires a tag name\n";
                return 2;
            }
            meta_tag = argv[++i];
        } else if (a == "--title") {
            if (i + 1 >= argc) {
                std::cerr << "error: --title requires a string\n";
                return 2;
            }
            schema_title = argv[++i];
        } else if (a == "--variant") {
            if (i + 1 >= argc) {
                std::cerr << "error: --variant requires K=V\n";
                return 2;
            }
            std::string kv = argv[++i];
            size_t eq = kv.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 >= kv.size()) {
                std::cerr << "error: invalid --variant spec (expected K=V): " << kv << "\n";
                return 2;
            }
            compose_variants[kv.substr(0, eq)] = kv.substr(eq + 1);
        } else if (a == "--rename-field") {
            if (i + 1 >= argc) {
                std::cerr << "error: --rename-field requires [OwnerType:]Old=New\n";
                return 2;
            }
            std::string spec = argv[++i];
            size_t eq = spec.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 >= spec.size()) {
                std::cerr << "error: invalid --rename-field spec: " << spec << "\n";
                return 2;
            }
            std::string lhs = spec.substr(0, eq);
            std::string rhs = spec.substr(eq + 1);
            vsl::refactor::CodemodRule r;
            r.id = "cli.rename_field." + std::to_string(codemod_rules.size() + 1);
            r.kind = vsl::refactor::CodemodOpKind::RenameField;
            size_t col = lhs.find(':');
            if (col != std::string::npos) {
                if (col == 0 || col + 1 >= lhs.size()) {
                    std::cerr << "error: invalid --rename-field owner:field spec: " << spec << "\n";
                    return 2;
                }
                r.match_owner_type = lhs.substr(0, col);
                r.match_name = lhs.substr(col + 1);
            } else {
                r.match_name = lhs;
            }
            r.new_name = rhs;
            codemod_rules.push_back(std::move(r));
        } else if (a == "--rename-type") {
            if (i + 1 >= argc) {
                std::cerr << "error: --rename-type requires Old=New\n";
                return 2;
            }
            std::string spec = argv[++i];
            size_t eq = spec.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 >= spec.size()) {
                std::cerr << "error: invalid --rename-type spec: " << spec << "\n";
                return 2;
            }
            vsl::refactor::CodemodRule r;
            r.id = "cli.rename_type." + std::to_string(codemod_rules.size() + 1);
            r.kind = vsl::refactor::CodemodOpKind::RenameType;
            r.match_name = spec.substr(0, eq);
            r.new_name = spec.substr(eq + 1);
            codemod_rules.push_back(std::move(r));
        } else if (a == "--rename-mount") {
            if (i + 1 >= argc) {
                std::cerr << "error: --rename-mount requires Old=New\n";
                return 2;
            }
            std::string spec = argv[++i];
            size_t eq = spec.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 >= spec.size()) {
                std::cerr << "error: invalid --rename-mount spec: " << spec << "\n";
                return 2;
            }
            vsl::refactor::CodemodRule r;
            r.id = "cli.rename_mount." + std::to_string(codemod_rules.size() + 1);
            r.kind = vsl::refactor::CodemodOpKind::RenameMount;
            r.match_name = spec.substr(0, eq);
            r.new_name = spec.substr(eq + 1);
            codemod_rules.push_back(std::move(r));
        } else if (a == "--workspace") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --workspace requires a directory path\n";
                return 2;
            }
            workspace_dir = argv[++i];
        } else if (a == "--backup") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --backup requires a directory path\n";
                return 2;
            }
            backup_dir = argv[++i];
        } else if (a == "--journal") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --journal requires a file path\n";
                return 2;
            }
            journal_path = argv[++i];
        } else if (a == "--doc") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --doc requires a file path\n";
                return 2;
            }
            dest_doc = argv[++i];
        } else if (a == "--path") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --path requires a path argument\n";
                return 2;
            }
            target_path = argv[++i];
        } else if (a == "--profile") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --profile requires a file path\n";
                return 2;
            }
            profile_paths.push_back(argv[++i]);
        } else if (a == "--out") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --out requires a file path\n";
                return 2;
            }
            out_path = argv[++i];
        } else if (a == "--cmd-out") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --cmd-out requires a non-empty file path\n";
                return 2;
            }
            cmd_out_path = argv[++i];
        } else if (a == "--stage") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --stage requires r1|r2|r3|r4\n";
                return 2;
            }
            stage_arg = argv[++i];
        } else if (a == "--var") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "error: --var requires K=V\n";
                return 2;
            }
            std::string kv = argv[++i];
            size_t eq = kv.find('=');
            if (eq == std::string::npos || eq == 0) {
                std::cerr << "error: invalid --var spec (expected K=V): " << kv << "\n";
                return 2;
            }
            eval_ctx.vars[kv.substr(0, eq)] = parse_cli_var_value(kv.substr(eq + 1));
        } else {
            args.push_back(std::move(a));
        }
    }

    // Lock before discovery and snapshotting, including the journal read on undo.
    std::optional<workspace_disk::WorkspaceGuard> workspace_guard;
    if (!workspace_dir.empty() && (cmd == "codemod" || cmd == "undo" || cmd == "rename" ||
        cmd == "move" || cmd == "inline" || cmd == "change-type" || cmd == "extract"))
        workspace_guard.emplace(workspace_dir, dry_run_flag);

    if (cmd == "--version" || cmd == "version") {
        std::cout << "verySL " << VSL_VERSION_STRING << "\n";
        return 0;
    }

    if (cmd == "bake-aot") {
        if (args.size() != 1) {
            std::cerr << "error: bake-aot requires exactly 1 input file\n";
            print_usage();
            return 2;
        }
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;
        auto prof = vsl::profile::ProfileIndex::with_bootstrap();
        if (!load_profiles(profile_paths, prof)) return 1;

        vsl::rules::AotBakeOptions bopts;
        if (!stage_arg.empty()) {
            if (stage_arg == "r1" || stage_arg == "R1") bopts.max_stage = vsl::rules::Stage::R1_Normalize;
            else if (stage_arg == "r2" || stage_arg == "R2") bopts.max_stage = vsl::rules::Stage::R2_Preview;
            else if (stage_arg == "r3" || stage_arg == "R3") bopts.max_stage = vsl::rules::Stage::R3_Expand;
            else if (stage_arg == "r4" || stage_arg == "R4") bopts.max_stage = vsl::rules::Stage::R4_Lower;
            else {
                std::cerr << "error: invalid --stage value (expected r1|r2|r3|r4): " << stage_arg << "\n";
                return 2;
            }
        }
        const bool out_is_vslb =
            !out_path.empty() && std::filesystem::path(out_path).extension() == ".vslb";
        bopts.include_hashes = !no_hashes_flag;
        bopts.include_index = true;
        bopts.index_kind = hash_index_flag ? vsl::wire::IndexKind::Hash : vsl::wire::IndexKind::Sorted;
        bopts.aligned_arrays = true;
        bopts.emit_vslb = out_is_vslb;
        bopts.emit_command_stream = !cmd_out_path.empty();

        const auto res = vsl::rules::bake_aot_expansion(m, prof, bopts);
        if (!res.ok) {
            std::cerr << "error: " << res.error << "\n";
            return 1;
        }
        if (!out_path.empty()) {
            if (out_is_vslb) {
                if (!write_file_bytes(out_path, res.vslb_bytes)) {
                    std::cerr << "error: cannot write " << out_path << "\n";
                    return 1;
                }
            } else if (!write_model_as(out_path, res.lowered_model)) {
                return 1;
            }
        } else if (cmd_out_path.empty()) {
            std::cout << vsl::text::print_model(res.lowered_model);
        }
        if (!cmd_out_path.empty()) {
            if (!write_file_bytes(cmd_out_path, res.command_stream_bytes)) {
                std::cerr << "error: cannot write " << cmd_out_path << "\n";
                return 1;
            }
        }
        if (!quiet_flag) {
            std::cerr << "baked AOT: " << res.active_node_count << " active node(s), "
                      << res.replaced_node_count << " replaced, "
                      << res.active_edge_count << " edge(s)";
            if (out_is_vslb) {
                std::cerr << ", vslb=" << res.vslb_bytes.size() << "B";
            }
            if (!cmd_out_path.empty()) {
                std::cerr << ", vslc=" << res.command_stream_bytes.size() << "B (" << res.command_count << " ops)";
            }
            std::cerr << "\n";
        }
        return 0;
    }

    if (cmd == "compose") {
        if (args.empty()) { print_usage(); return 2; }
        std::vector<vsl::Model> layers;
        layers.reserve(args.size());
        for (const auto& lp : args) {
            vsl::Model m;
            if (!load_any(lp, m)) return 1;
            layers.push_back(std::move(m));
        }
        auto res = vsl::compose::compose_models(layers, compose_variants, !no_prune_inactive_flag);
        if (!res.ok) {
            for (const auto& e : res.errors) std::cerr << "error: " << e << "\n";
            return 1;
        }
        if (out_path.empty()) {
            std::cout << vsl::text::print_model(res.model);
        } else if (!write_model_as(out_path, res.model)) {
            return 1;
        }
        return 0;
    }

    if (cmd == "sparse-over") {
        if (args.size() != 2) { print_usage(); return 2; }
        vsl::Model base_m, edit_m;
        if (!load_any(args[0], base_m) || !load_any(args[1], edit_m)) return 1;
        vsl::Model sparse = vsl::compose::compute_sparse_over(base_m, edit_m);
        if (out_path.empty()) {
            std::cout << vsl::text::print_model(sparse);
        } else if (!write_model_as(out_path, sparse)) {
            return 1;
        }
        return 0;
    }

    if (cmd == "codemod") {
        if (workspace_dir.empty() || codemod_rules.empty()) { print_usage(); return 2; }
        auto files = collect_workspace_files(workspace_dir);
        if (files.empty()) {
            std::cerr << "error: no .vsl/.vslb documents found under " << workspace_dir << "\n";
            return 1;
        }
        vsl::refactor::RefactorWorkspace ws;
        Inputs inputs;
        if (!load_workspace_parallel(files, ws, inputs)) return 1;
        auto rep = vsl::refactor::run_codemod(ws, codemod_rules, dry_run_flag);
        if (!rep.ok) {
            for (const auto& e : rep.errors) std::cerr << "error: " << e << "\n";
            return 1;
        }
        std::cerr << "codemod: scanned " << rep.docs_scanned << " doc(s), modified "
                  << rep.docs_modified << " doc(s), " << rep.total_replacements
                  << " replacement(s)" << (dry_run_flag ? " [dry-run]" : "") << "\n";
        if (!dry_run_flag && rep.docs_modified > 0) {
            std::vector<std::string> changed;
            for (const auto& dr : rep.results) changed.push_back(dr.doc_path);
            commit_workspace(changed, ws, inputs, workspace_dir, backup_dir, journal_path);
        }
        return 0;
    }

    if (cmd == "check") {
        if (args.empty()) { print_usage(); return 2; }
        auto prof = vsl::profile::ProfileIndex::with_bootstrap();
        if (!load_profiles(profile_paths, prof)) return 1;
        int rc = 0;
        for (const auto& path : args) {
            vsl::Model m;
            if (!load_any(path, m)) { rc = 1; continue; }
            if (!profile_paths.empty() || !eval_ctx.vars.empty()) {
                auto sem = vsl::sema::analyze(m, prof, eval_ctx);
                for (const auto& d : sem.diags) {
                    std::cerr << path << " [" << d.path << "]: " << d.code << ": " << d.message << "\n";
                }
                if (sem.has_errors()) { rc = 1; continue; }
                if (no_dangling_refs_flag) {
                    vsl::sema::InvariantSet inv;
                    inv.no_dangling_refs = true;
                    const auto violations = vsl::sema::check_invariants(m, inv);
                    for (const auto& v : violations) {
                        std::cerr << path << " [" << v.path << "]: " << v.rule << ": " << v.message << "\n";
                    }
                    if (!violations.empty()) { rc = 1; continue; }
                }
                std::cout << path << ": ok (" << m.root_entries.size() << " entries, "
                          << sem.graph.nodes.size() - 1 << " nodes, "
                          << sem.graph.edges.size() << " edges)\n";
            } else {
                const auto errors = m.metadata_errors();
                for (const auto& error : errors) std::cerr << path << ": " << error << '\n';
                if (!errors.empty()) { rc = 1; continue; }
                if (no_dangling_refs_flag) {
                    vsl::sema::InvariantSet inv;
                    inv.no_dangling_refs = true;
                    const auto violations = vsl::sema::check_invariants(m, inv);
                    for (const auto& v : violations) {
                        std::cerr << path << " [" << v.path << "]: " << v.rule << ": " << v.message << "\n";
                    }
                    if (!violations.empty()) { rc = 1; continue; }
                }
                std::cout << path << ": ok (" << m.root_entries.size() << " entries)\n";
            }
        }
        return rc;
    }

    if (cmd == "eval") {
        if (args.size() != 1) { print_usage(); return 2; }
        auto prof = vsl::profile::ProfileIndex::with_bootstrap();
        if (!load_profiles(profile_paths, prof)) return 1;
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;
        auto sem = vsl::sema::analyze(m, prof, eval_ctx);
        for (const auto& d : sem.diags) {
            std::cerr << args[0] << " [" << d.path << "]: " << d.code << ": " << d.message << "\n";
        }
        std::vector<std::string> keys;
        keys.reserve(sem.evaluated.size());
        for (const auto& [k, _] : sem.evaluated) keys.push_back(k);
        std::sort(keys.begin(), keys.end());
        for (const auto& k : keys) {
            std::cout << k << " = " << sem.evaluated.at(k).to_string() << "\n";
        }
        return sem.has_errors() ? 1 : 0;
    }

    if (cmd == "graph") {
        if (args.size() != 1) { print_usage(); return 2; }
        auto prof = vsl::profile::ProfileIndex::with_bootstrap();
        if (!load_profiles(profile_paths, prof)) return 1;
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;
        auto sem = vsl::sema::analyze(m, prof, eval_ctx);
        if (dot_flag) {
            std::cout << "digraph verySL {\n";
            for (size_t i = 1; i < sem.graph.nodes.size(); ++i) {
                const auto& n = sem.graph.nodes[i];
                std::cout << "  n" << n.id << " [label=\"" << n.canonical_path << "\"];\n";
            }
            for (const auto& e : sem.graph.edges) {
                if (e.from_node != 0 && e.to_node != 0) {
                    std::cout << "  n" << e.from_node << " -> n" << e.to_node
                              << " [label=\"" << edge_kind_name(e.kind) << "\"];\n";
                }
            }
            std::cout << "}\n";
        } else {
            std::cout << "nodes: " << (sem.graph.nodes.size() - 1)
                      << ", edges: " << sem.graph.edges.size() << "\n";
            for (const auto& e : sem.graph.edges) {
                std::cout << "  " << sem.graph.nodes[e.from_node].canonical_path
                          << " --[" << edge_kind_name(e.kind) << "]--> " << e.to_path << "\n";
            }
        }
        return 0;
    }

    if (cmd == "refs") {
        if (args.size() != 1) { print_usage(); return 2; }
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;
        const auto index = vsl::RelationIndex::build(m);
        if (cycles_flag) {
            const auto cycles = index.find_cycles();
            for (const auto& cycle : cycles) {
                for (size_t i = 0; i < cycle.size(); ++i) {
                    if (i > 0) std::cout << " -> ";
                    std::cout << cycle[i];
                }
                std::cout << "\n";
            }
            return cycles.empty() ? 0 : 1;
        }
        if (!meta_tag.empty()) {
            for (const auto& p : index.find_by_meta(meta_tag)) std::cout << p << "\n";
            return 0;
        }
        if (!target_path.empty()) {
            if (closure_flag) {
                const auto list = reverse_flag ? index.reverse_closure(target_path)
                                               : index.dependency_closure(target_path);
                for (const auto& p : list) std::cout << p << "\n";
            } else {
                const auto edges = reverse_flag ? index.incoming(target_path)
                                                : index.outgoing(target_path);
                for (const auto& e : edges) {
                    std::cout << e.from << " -> " << e.to << "\n";
                }
            }
            return 0;
        }
        for (const auto& p : index.all_paths()) {
            for (const auto& e : index.outgoing(p)) {
                std::cout << e.from << " -> " << e.to << "\n";
            }
        }
        return 0;
    }

    if (cmd == "schema") {
        if (args.size() != 1) { print_usage(); return 2; }
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;
        const std::string out = vsl::sema::export_json_schema(m, schema_title, 2);
        if (!out_path.empty()) {
            std::vector<vsl::u8> bytes(out.begin(), out.end());
            if (!write_file_bytes(out_path, bytes)) {
                std::cerr << "error: cannot write " << out_path << "\n";
                return 1;
            }
        } else {
            std::cout << out;
            if (out.empty() || out.back() != '\n') std::cout << "\n";
        }
        return 0;
    }

    if (cmd == "fmt") {
        if (args.empty()) { print_usage(); return 2; }
        int rc = 0;
        for (const auto& path : args) {
            vsl::Model m;
            if (!load_any(path, m)) { rc = 1; continue; }
            std::string out = vsl::text::print_model(m);
            if (write_flag) {
                std::vector<vsl::u8> bytes(out.begin(), out.end());
                if (!write_file_bytes(path, bytes)) {
                    std::cerr << "error: cannot write " << path << "\n";
                    rc = 1;
                }
            } else {
                std::cout << out;
            }
        }
        return rc;
    }

    if (cmd == "pack") {
        if (args.size() != 2) { print_usage(); return 2; }
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;
        vsl::wire::EncodeOptions opts;
        opts.include_hashes = true;
        opts.include_spans = full_flag;
        opts.include_source = full_flag;
        opts.include_index = full_flag || index_flag || hash_index_flag;
        opts.index_kind = hash_index_flag ? vsl::wire::IndexKind::Hash
                                          : vsl::wire::IndexKind::Sorted;
        auto bin = vsl::wire::encode(m, opts);
        if (!write_file_bytes(args[1], bin)) {
            std::cerr << "error: cannot write " << args[1] << "\n";
            return 1;
        }
        std::cout << "packed " << args[0] << " -> " << args[1] << " (" << bin.size() << " bytes)\n";
        return 0;
    }

    if (cmd == "unpack") {
        if (args.empty() || args.size() > 2) { print_usage(); return 2; }
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;
        std::string out = vsl::text::print_model(m);
        if (args.size() == 2) {
            std::vector<vsl::u8> bytes(out.begin(), out.end());
            if (!write_file_bytes(args[1], bytes)) {
                std::cerr << "error: cannot write " << args[1] << "\n";
                return 1;
            }
        } else {
            std::cout << out;
        }
        return 0;
    }

    if (cmd == "hash") {
        if (args.empty()) { print_usage(); return 2; }
        int rc = 0;
        for (const auto& path : args) {
            vsl::Model m;
            if (!load_any(path, m)) { rc = 1; continue; }
            auto h = vsl::hash_model(m);
            std::cout << path << ": " << std::hex << std::setw(16) << std::setfill('0') << h << std::dec << "\n";
        }
        return rc;
    }

    if (cmd == "diff") {
        if (args.size() != 2) { print_usage(); return 2; }
        vsl::Model a, b;
        if (!load_any(args[0], a) || !load_any(args[1], b)) return 1;
        if (value_delta_flag) {
            auto vd = vsl::try_diff_compact(a, b);
            if (!vd) {
                std::cerr << "error: document root skeleton differs; cannot emit a compact value delta (falling back to a structural diff)\n";
                return 1;
            }
            std::cout << "struct_hash: " << std::hex << vd->struct_hash
                      << std::dec << " changes: " << vd->changes.size()
                      << " container_ops: " << vd->container_ops.size() << "\n";
            if (!out_path.empty()) {
                vsl::wire::ValueDeltaEncodeOptions vopts;
                vopts.include_hashes = !no_hashes_flag;
                auto bin = vsl::wire::encode_value_delta(*vd, vopts);
                if (!write_file_bytes(out_path, bin)) {
                    std::cerr << "error: cannot write value delta " << out_path << "\n";
                    return 1;
                }
                std::cout << "wrote DLT3 value delta: " << out_path << " (" << bin.size() << " bytes)\n";
            }
            return 0;
        }
        auto patch = vsl::diff_models(a, b);
        std::cout << vsl::format_patch(patch);
        if (!out_path.empty()) {
            auto bin = vsl::wire::encode_patch(patch);
            if (!write_file_bytes(out_path, bin)) {
                std::cerr << "error: cannot write patch " << out_path << "\n";
                return 1;
            }
            std::cout << "wrote DELT patch: " << out_path << " (" << bin.size() << " bytes)\n";
        }
        return 0;
    }

    if (cmd == "patch") {
        if (args.size() < 2 || args.size() > 3) { print_usage(); return 2; }
        vsl::Model base;
        if (!load_any(args[0], base)) return 1;
        std::vector<vsl::u8> pbytes;
        if (!read_file_bytes(args[1], pbytes)) {
            std::cerr << "error: cannot read patch file " << args[1] << "\n";
            return 1;
        }
        vsl::Model patched;
        try {
            if (vsl::wire::is_value_delta(pbytes)) {
                auto vd = vsl::wire::decode_value_delta(pbytes);
                patched = vsl::apply_value_delta(base, vd);
            } else if (vsl::wire::is_vsld(pbytes)) {
                auto patch = vsl::wire::decode_patch(pbytes);
                patched = vsl::apply_patch(base, patch);
            } else {
                std::cerr << "error: invalid DELT/DLT3 patch file " << args[1] << "\n";
                return 1;
            }
        } catch (const std::exception& ex) {
            std::cerr << "error: failed to apply patch " << args[1] << ": " << ex.what() << "\n";
            return 1;
        }
        if (args.size() == 3) {
            if (!write_model_as(args[2], patched)) return 1;
        } else {
            std::cout << vsl::text::print_model(patched);
        }
        return 0;
    }

    if (cmd == "lower") {
        if (args.size() != 1) { print_usage(); return 2; }
        auto prof = vsl::profile::ProfileIndex::with_bootstrap();
        std::vector<vsl::profile::ProfileDiag> pdiags;
        for (const auto& pp : profile_paths) {
            vsl::Model pm;
            if (!load_any(pp, pm)) return 1;
            if (!prof.load_model(pm, pdiags, {.allow_bootstrap_redefine = true})) {
                for (const auto& d : pdiags) std::cerr << d.code << ": " << d.message << "\n";
                return 1;
            }
        }
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;
        auto sema_res = vsl::sema::analyze(m, prof);
        for (const auto& d : sema_res.diags) std::cerr << d.code << " [" << d.path << "]: " << d.message << "\n";
        if (sema_res.has_errors()) return 1;
        vsl::rules::RuleRegistry reg;
        auto rctx = reg.run(m, prof, sema_res, vsl::rules::Stage::R4_Lower);
        for (const auto& d : rctx.diags) std::cerr << d.code << " [" << d.origin_path << "]: " << d.message << "\n";
        if (rctx.has_errors()) return 1;
        vsl::Model lowered = vsl::rules::export_lowered_model(rctx);
        if (!out_path.empty()) {
            if (!write_model_as(out_path, lowered)) return 1;
        } else {
            std::cout << vsl::text::print_model(lowered);
        }
        return 0;
    }

    if (cmd == "lsp") {
        vsl::lsp::LspServer server;
        std::vector<vsl::profile::ProfileDiag> pdiags;
        for (const auto& pp : profile_paths) {
            std::vector<vsl::u8> bytes;
            if (!read_file_bytes(pp, bytes)) {
                std::cerr << "error: cannot open profile " << pp << "\n";
                return 1;
            }
            std::string_view sv(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            if (!server.session().load_profile_text(sv, pdiags)) {
                for (const auto& d : pdiags) std::cerr << d.code << ": " << d.message << "\n";
                return 1;
            }
        }
        server.run_async(std::cin, std::cout);
        return 0;
    }


    if (cmd == "abi") {
        // ABI gate: classify a change between two documents.
        // Exits non-zero on a breaking change so CI can fail on it.
        if (args.size() != 2) { print_usage(); return 2; }
        vsl::Model base, head;
        if (!load_any(args[0], base)) return 1;
        if (!load_any(args[1], head)) return 1;

        vsl::sema::AbiOptions opts;
        opts.include_decorator_values = strict_values_flag;
        const vsl::sema::ChangeClass c = vsl::sema::classify_change(base, head, opts);

        if (!quiet_flag) {
            std::cout << "abi: " << vsl::sema::change_class_name(c) << "\n"
                      << "  base " << vsl::hash_model(base) << "\n"
                      << "  head " << vsl::hash_model(head) << "\n"
                      << "  abi  " << vsl::sema::abi_hash(base, opts) << " -> "
                      << vsl::sema::abi_hash(head, opts) << "\n";
        }
        // Identical and cosmetic changes pass; only a breaking change fails.
        return c == vsl::sema::ChangeClass::Breaking ? 3 : 0;
    }

    if (cmd == "impact") {
        // Impact analysis for one entry: what it depends on, or what depends on it.
        if (args.size() != 1) { print_usage(); return 2; }
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;

        const auto edges = vsl::vcs::extract_dependencies(m);
        const std::string target = target_path.empty() ? args[0] : target_path;

        std::vector<vsl::vcs::DependencyEdge> hits;
        for (const auto& e : edges) {
            const bool match = reverse_flag ? (e.to_path == target) : (e.from_path == target);
            if (match) hits.push_back(e);
        }

        std::cout << (reverse_flag ? "dependents of " : "dependencies of ") << target << ": "
                  << hits.size() << "\n";
        for (const auto& e : hits) {
            std::cout << "  " << (reverse_flag ? e.from_path : e.to_path) << "  [" << e.link_kind
                      << "]\n";
        }
        return 0;
    }


    if (cmd == "undo" && !workspace_dir.empty() && !journal_path.empty()) {
        // Structural undo: the journal holds the INVERSE patch of every document
        // the refactor touched, so this needs only the journal and the current
        // files, not the originals.
        auto contents = workspace_disk::snapshot(workspace_disk::destination(journal_path));
        if (!contents) throw std::runtime_error("missing journal: " + journal_path);
        auto& raw = *contents;
        if (raw.size() < 8 || std::memcmp(raw.data(), "VSU2", 4) != 0) {
            std::cerr << "error: not a verySL undo journal: " << journal_path << "\n";
            return 1;
        }
        size_t pos = 4;
        vsl::u32 count = 0;
        std::memcpy(&count, raw.data() + pos, sizeof(count));
        pos += sizeof(count);

        struct Entry { std::string doc; std::uint64_t digest; vsl::Patch patch; };
        std::vector<Entry> entries;
        auto take_u32 = [&](vsl::u32& out) {
            if (pos + sizeof(out) > raw.size()) return false;
            std::memcpy(&out, raw.data() + pos, sizeof(out));
            pos += sizeof(out);
            return true;
        };
        for (vsl::u32 i = 0; i < count; ++i) {
            vsl::u32 dlen = 0, plen = 0;
            if (!take_u32(dlen) || pos + dlen > raw.size()) {
                std::cerr << "error: journal is truncated\n";
                return 1;
            }
            Entry e;
            e.doc.assign(reinterpret_cast<const char*>(raw.data() + pos), dlen);
            pos += dlen;
            if (raw.size() - pos < sizeof(e.digest)) throw std::runtime_error("journal is truncated");
            std::memcpy(&e.digest, raw.data() + pos, sizeof(e.digest));
            pos += sizeof(e.digest);
            if (!take_u32(plen) || pos + plen > raw.size()) {
                std::cerr << "error: journal is truncated\n";
                return 1;
            }
            try {
                e.patch = vsl::wire::decode_patch(std::span<const vsl::u8>(raw.data() + pos, plen));
            } catch (const std::exception& ex) {
                std::cerr << "error: journal patch for " << e.doc << " is unreadable: "
                          << ex.what() << "\n";
                return 1;
            }
            pos += plen;
            entries.push_back(std::move(e));
        }

        if (pos != raw.size()) throw std::runtime_error("trailing journal data");
        const auto root = std::filesystem::canonical(workspace_dir);
        vsl::refactor::RefactorWorkspace ws;
        Inputs inputs;
        inputs.emplace(workspace_disk::destination(journal_path), std::move(raw));
        std::vector<std::string> changed;
        for (const auto& e : entries) {
            if (e.doc.find('\0') != std::string::npos) throw std::runtime_error("invalid journal path");
            const auto path = workspace_disk::document(root, e.doc);
            auto [it, unique] = inputs.try_emplace(path);
            if (!unique) throw std::runtime_error("duplicate journal path: " + e.doc);
            vsl::Model m;
            if (!load_any(e.doc, m, nullptr, &it->second)) return 1;
            if (vsl::xxh3_64(it->second.data(), it->second.size()) != e.digest)
                throw std::runtime_error("document changed since journal was written: " + e.doc);
            ws.add_document(e.doc, std::move(m));
            changed.push_back(e.doc);
        }

        for (const auto& e : entries) {
            vsl::Model* m = ws.mutable_document(e.doc);
            if (!m) continue;
            try {
                *m = vsl::apply_patch(*m, e.patch);
            } catch (const std::exception& ex) {
                std::cerr << "error: cannot undo " << e.doc << ": " << ex.what() << "\n";
                return 1;
            }
        }
        if (dry_run_flag) return 0;
        commit_workspace(changed, ws, inputs, workspace_dir, backup_dir, {});
        std::cerr << "undid " << entries.size() << " document(s) from " << journal_path << "\n";
        return 0;
    }


    if (cmd == "change-type" && !workspace_dir.empty()) {
        if (args.size() != 2) { print_usage(); return 2; }
        auto prof = vsl::profile::ProfileIndex::with_bootstrap();
        if (!load_profiles(profile_paths, prof)) return 1;
        return run_workspace_refactor(workspace_dir, "change-type.workspace", args[0], args[1],
                                      &prof, backup_dir, journal_path, dry_run_flag);
    }

    if (cmd == "extract" && !workspace_dir.empty()) {
        if (args.size() != 2) { print_usage(); return 2; }
        return run_workspace_refactor(workspace_dir, "extract.workspace", args[0], args[1],
                                      nullptr, backup_dir, journal_path, dry_run_flag);
    }

    if (cmd == "change-type") {
        // Change an entry's declared type, preserving its value.
        if (args.size() != 3) { print_usage(); return 2; }
        auto prof = vsl::profile::ProfileIndex::with_bootstrap();
        if (!load_profiles(profile_paths, prof)) return 1;
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;

        vsl::refactor::RefactorRequest req;
        req.kind = "change-type";
        req.model = m;
        req.profile = &prof;
        req.target_path = args[1];
        req.new_type = args[2];

        auto registry = vsl::refactor::builtin_registry();
        vsl::refactor::RefactorEngine eng(&registry);
        const auto plan = eng.plan(req);
        if (!plan.ok) {
            std::cerr << "error: " << plan.error << "\n";
            return 1;
        }
        vsl::Model out;
        std::string err;
        if (!vsl::refactor::RefactorEngine::apply(plan, m, out, err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        std::cerr << "changed type of " << plan.target_path << " (abi="
                  << vsl::sema::change_class_name(plan.abi) << ")\n";
        if (out_path.empty()) {
            std::cout << vsl::text::print_model(out);
        } else if (!write_model_as(out_path, out)) {
            return 1;
        }
        return 0;
    }

    if (cmd == "inline" && !workspace_dir.empty()) {
        if (args.size() != 1) { print_usage(); return 2; }
        return run_workspace_refactor(workspace_dir, "inline.workspace", args[0], "",
                                      nullptr, backup_dir, journal_path, dry_run_flag);
    }

    if (cmd == "inline") {
        // Substitute an entry's value at every reference site and delete it.
        if (args.size() != 2) { print_usage(); return 2; }
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;

        vsl::refactor::RefactorRequest req;
        req.kind = "inline";
        req.model = m;
        req.target_path = args[1];

        auto registry = vsl::refactor::builtin_registry();
        vsl::refactor::RefactorEngine eng(&registry);
        const auto plan = eng.plan(req);
        if (!plan.ok) {
            std::cerr << "error: " << plan.error << "\n";
            return 1;
        }
        vsl::Model out;
        std::string err;
        if (!vsl::refactor::RefactorEngine::apply(plan, m, out, err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        std::cerr << "inlined " << plan.target_path << " into "
                  << plan.rewritten_refs.size() << " site(s)\n";
        if (out_path.empty()) {
            std::cout << vsl::text::print_model(out);
        } else if (!write_model_as(out_path, out)) {
            return 1;
        }
        return 0;
    }

    if (cmd == "extract") {
        // Wrap an entry in a new named container entry.
        if (args.size() != 3) { print_usage(); return 2; }
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;

        vsl::refactor::RefactorRequest req;
        req.kind = "extract";
        req.model = m;
        req.target_path = args[1];
        req.new_name = args[2];

        auto registry = vsl::refactor::builtin_registry();
        vsl::refactor::RefactorEngine eng(&registry);
        const auto plan = eng.plan(req);
        if (!plan.ok) {
            std::cerr << "error: " << plan.error << "\n";
            return 1;
        }
        vsl::Model out;
        std::string err;
        if (!vsl::refactor::RefactorEngine::apply(plan, m, out, err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        for (const auto& w : plan.warnings) std::cerr << "warning: " << w << "\n";
        std::cerr << "extracted " << plan.target_path << " -> " << plan.new_path << " ("
                  << plan.rewritten_refs.size() << " reference site(s))\n";
        if (out_path.empty()) {
            std::cout << vsl::text::print_model(out);
        } else if (!write_model_as(out_path, out)) {
            return 1;
        }
        return 0;
    }

    if (cmd == "rename" && !workspace_dir.empty()) {
        // Cross-document rename: every .vsl under DIR is loaded, references are
        // resolved through `using` imports and absolute package paths, and each
        // affected document is rewritten in place.
        if (args.size() != 2) { print_usage(); return 2; }
        const std::vector<std::string> files = collect_workspace_files(workspace_dir);
        if (files.empty()) {
            std::cerr << "error: no .vsl files under " << workspace_dir << "\n";
            return 1;
        }

        vsl::refactor::RefactorWorkspace ws;
        Inputs inputs;
        if (!load_workspace_parallel(files, ws, inputs)) return 1;

        vsl::refactor::RefactorRequest req;
        req.kind = "rename.workspace";
        req.workspace = &ws;
        req.target_path = args[0];
        req.new_name = args[1];

        auto registry = vsl::refactor::builtin_registry();
        vsl::refactor::RefactorEngine eng(&registry);
        const auto plan = eng.plan(req);
        if (!plan.ok) {
            std::cerr << "error: " << plan.error << "\n";
            return 1;
        }

        std::string err;
        if (!vsl::refactor::RefactorEngine::apply_workspace(plan, ws, err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        for (const auto& w : plan.warnings) std::cerr << "warning: " << w << "\n";
        std::cerr << "renamed " << plan.target_path << " -> " << plan.new_path << " in "
                  << plan.documents.size() << " document(s)\n";

        return commit_workspace_result(plan, ws, inputs, workspace_dir, backup_dir, journal_path, dry_run_flag);
    }

    if (cmd == "move" && !workspace_dir.empty()) {
        // Cross-document move: detaches the subtree from its source document and
        // clones it into the destination, rewriting references in every document.
        if (args.size() != 2) { print_usage(); return 2; }
        const std::vector<std::string> files = collect_workspace_files(workspace_dir);
        if (files.empty()) {
            std::cerr << "error: no .vsl files under " << workspace_dir << "\n";
            return 1;
        }

        vsl::refactor::RefactorWorkspace ws;
        Inputs inputs;
        if (!load_workspace_parallel(files, ws, inputs)) return 1;

        // `--doc` is matched against the loaded document keys: exact first, then
        // by filename, so `./app.vsl` and `app.vsl` both work.
        std::string resolved_dest = dest_doc;
        if (!resolved_dest.empty() && !ws.find_document(resolved_dest)) {
            resolved_dest.clear();
            const auto canonical = std::filesystem::weakly_canonical(std::filesystem::absolute(dest_doc)).string();
            if (ws.find_document(canonical)) resolved_dest = canonical;
        }
        if (!dest_doc.empty() && resolved_dest.empty()) {
            for (const auto& f : files) {
                if (std::filesystem::path(f).filename().string() == dest_doc) {
                    if (!resolved_dest.empty()) throw std::runtime_error("ambiguous --doc: " + dest_doc);
                    resolved_dest = f;
                }
            }
            if (resolved_dest.empty()) {
                std::cerr << "error: --doc does not match any loaded document: " << dest_doc << "\n";
                return 1;
            }
        }

        vsl::refactor::RefactorRequest req;
        req.kind = "move.workspace";
        req.workspace = &ws;
        req.target_path = args[0];
        req.new_parent_path = args[1];
        req.new_parent_doc = resolved_dest;

        auto registry = vsl::refactor::builtin_registry();
        vsl::refactor::RefactorEngine eng(&registry);
        const auto plan = eng.plan(req);
        if (!plan.ok) {
            std::cerr << "error: " << plan.error << "\n";
            return 1;
        }

        std::string err;
        if (!vsl::refactor::RefactorEngine::apply_workspace(plan, ws, err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        for (const auto& w : plan.warnings) std::cerr << "warning: " << w << "\n";
        std::cerr << "moved " << plan.target_path << " -> " << plan.new_path << " in "
                  << plan.documents.size() << " document(s)\n";

        return commit_workspace_result(plan, ws, inputs, workspace_dir, backup_dir, journal_path, dry_run_flag);
    }

    if (cmd == "rename") {
        // Structural rename: produces an invertible patch, not text edits.
        if (args.size() != 3) { print_usage(); return 2; }
        vsl::Model m;
        if (!load_any(args[0], m)) return 1;

        vsl::refactor::RefactorRequest req;
        req.kind = "rename";
        req.model = m;
        req.target_path = args[1];
        req.new_name = args[2];

        auto registry = vsl::refactor::builtin_registry();
        vsl::refactor::RefactorEngine eng(&registry);
        const auto plan = eng.plan(req);
        if (!plan.ok) {
            std::cerr << "error: " << plan.error << "\n";
            return 1;
        }

        vsl::Model out;
        std::string err;
        if (!vsl::refactor::RefactorEngine::apply(plan, m, out, err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }

        for (const auto& w : plan.warnings) std::cerr << "warning: " << w << "\n";
        std::cerr << "renamed " << plan.target_path << " -> " << plan.new_path << " ("
                  << plan.rewritten_refs.size() << " reference site(s), abi="
                  << vsl::sema::change_class_name(plan.abi) << ")\n";

        if (out_path.empty()) {
            std::cout << vsl::text::print_model(out);
        } else if (!write_model_as(out_path, out)) {
            return 1;
        }
        return 0;
    }

    print_usage();
    return 2;
} catch (const std::exception& ex) {
    std::cerr << "error: " << ex.what() << '\n';
    return 1;
}
