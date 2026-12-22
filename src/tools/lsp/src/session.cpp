#include "vsl/lsp/session.hpp"

#include "vsl/refactor/refactor.hpp"
#include "vsl/sema/resolve.hpp"
#include "vsl/sema/uid.hpp"

#include <bit>

#include "vsl/model/hash.hpp"
#include "vsl/model/xxh3.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <unordered_set>

namespace vsl::lsp {

namespace {

double now_ms() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

bool stat_file(const std::string& path, u64& size, u64& mtime_ns) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) return false;
    size = static_cast<u64>(std::filesystem::file_size(path, ec));
    if (ec) return false;
    auto t = std::filesystem::last_write_time(path, ec);
    if (ec) return false;
    mtime_ns = static_cast<u64>(t.time_since_epoch().count());
    return true;
}

std::string hex_u64(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
}

bool is_trivia_text(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (std::isspace(c)) {
            ++i;
            continue;
        }
        if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '/') {
            i += 2;
            while (i < s.size() && s[i] != '\n') ++i;
            continue;
        }
        return false;
    }
    return true;
}

size_t count_newlines(std::string_view s, size_t b, size_t e) {
    size_t n = 0;
    for (size_t i = b; i < e && i < s.size(); ++i) {
        if (s[i] == '\n') ++n;
    }
    return n;
}

bool read_file_text(const std::string& path, std::string& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    out.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    return true;
}

u32 entry_body_container(const Model& m, const EntryRec& e) {
    if (e.tail == 0 || e.tail >= m.tails.size()) return 0;
    const TailRec& t = m.tails[e.tail];
    if (t.kind == TailKind::Body) return t.a;
    if (t.kind == TailKind::Bare && t.a != 0 && t.a < m.values.size() &&
        m.values[t.a].kind == ValueKind::Container) {
        return static_cast<u32>(m.values[t.a].payload);
    }
    if (t.kind == TailKind::Typed && t.b != 0 && t.b < m.tails.size()) {
        const TailRec& init = m.tails[t.b];
        if (init.kind == TailKind::Body) return init.a;
        if (init.kind == TailKind::Bare && init.a != 0 && init.a < m.values.size() &&
            m.values[init.a].kind == ValueKind::Container) {
            return static_cast<u32>(m.values[init.a].payload);
        }
    }
    return 0;
}

std::string entry_string_value(const Model& m, const EntryRec& e) {
    if (e.tail == 0 || e.tail >= m.tails.size()) return "";
    const TailRec& t = m.tails[e.tail];
    u32 vid = 0;
    if (t.kind == TailKind::Bind) {
        vid = t.a;
    } else if (t.kind == TailKind::Typed && t.b != 0 && t.b < m.tails.size()) {
        const TailRec& init = m.tails[t.b];
        if (init.kind == TailKind::Bind) vid = init.a;
    }
    if (vid != 0 && vid < m.values.size() && m.values[vid].kind == ValueKind::String) {
        return std::string(m.str(static_cast<u32>(m.values[vid].payload)));
    }
    return "";
}

std::string find_child_string(const Model& m, u32 entry_id, std::string_view field_name) {
    if (entry_id == 0 || entry_id >= m.entries.size()) return "";
    u32 body = entry_body_container(m, m.entries[entry_id]);
    if (body == 0 || body >= m.containers.size()) return "";
    const ContainerRec& cont = m.containers[body];
    for (u32 i = 0; i < cont.entries_cnt; ++i) {
        u32 cid = m.chld[cont.entries_off + i];
        if (cid == 0 || cid >= m.entries.size()) continue;
        const EntryRec& c = m.entries[cid];
        if (m.format_ref(c.head) == field_name) {
            return entry_string_value(m, c);
        }
    }
    return "";
}

void validate_rule_container(const Model& m,
                             u32 cont_id,
                             const std::string& rule_path,
                             const std::string& match_type,
                             const std::unordered_set<std::string>& valid_fields,
                             bool has_concrete_match_type,
                             std::vector<DiagnosticItem>& diags);

void validate_rule_templates(const Model& m,
                             u32 entry_id,
                             const std::string& rule_path,
                             const std::string& match_type,
                             const std::unordered_set<std::string>& valid_fields,
                             bool has_concrete_match_type,
                             std::vector<DiagnosticItem>& diags) {
    if (entry_id == 0 || entry_id >= m.entries.size()) return;
    const EntryRec& e = m.entries[entry_id];
    std::string ename = m.format_ref(e.head);
    std::string s = entry_string_value(m, e);
    if (!s.empty()) {
        if ((ename == "from" || ename == "to") && s == "self") {
            diags.push_back({"W2002", rule_path,
                             "verySL is keyword-free; use '.' instead of 'self' to reference the matched host node"});
        }
        size_t pos = 0;
        while ((pos = s.find("${", pos)) != std::string::npos) {
            size_t end = s.find('}', pos + 2);
            if (end == std::string::npos) break;
            std::string expr = s.substr(pos + 2, end - (pos + 2));
            if (expr == "self" || expr.rfind("self.", 0) == 0) {
                diags.push_back({"W2002", rule_path,
                                 "verySL is keyword-free; use '.' prefix (e.g. '${.name}') instead of '${" + expr + "}'"});
            } else if (!expr.empty() && expr[0] == '.') {
                bool is_builtin = (expr == ".name" || expr == ".type" || expr == ".path" ||
                                   expr == ".item.name" || expr == ".item.type" || expr == ".item.dir");
                if (!is_builtin && has_concrete_match_type) {
                    std::string fld = expr.substr(1);
                    if (valid_fields.count(fld) == 0) {
                        diags.push_back({"W2002", rule_path,
                                         "unknown field '" + fld + "' on matched type '" + match_type +
                                             "' in Rule template '${" + expr + "}'"});
                    }
                }
            }
            pos = end + 1;
        }
    }
    // Recurse into Body container OR Bind-to-Container value (e.g. `emit = [ { ... } ]`)
    u32 body = entry_body_container(m, e);
    if (body != 0) {
        validate_rule_container(m, body, rule_path, match_type, valid_fields, has_concrete_match_type, diags);
    }
    if (e.tail != 0 && e.tail < m.tails.size()) {
        const TailRec& t = m.tails[e.tail];
        u32 vid = 0;
        if (t.kind == TailKind::Bind) vid = t.a;
        else if (t.kind == TailKind::Typed && t.b != 0 && t.b < m.tails.size() &&
                 m.tails[t.b].kind == TailKind::Bind) {
            vid = m.tails[t.b].a;
        }
        if (vid != 0 && vid < m.values.size()) {
            const ValueRec& v = m.values[vid];
            if (v.kind == ValueKind::Container) {
                validate_rule_container(m, static_cast<u32>(v.payload), rule_path,
                                        match_type, valid_fields, has_concrete_match_type, diags);
            } else if (v.kind == ValueKind::Entry) {
                validate_rule_templates(m, static_cast<u32>(v.payload), rule_path,
                                        match_type, valid_fields, has_concrete_match_type, diags);
            }
        }
    }
}

void validate_rule_container(const Model& m,
                             u32 cont_id,
                             const std::string& rule_path,
                             const std::string& match_type,
                             const std::unordered_set<std::string>& valid_fields,
                             bool has_concrete_match_type,
                             std::vector<DiagnosticItem>& diags) {
    if (cont_id == 0 || cont_id >= m.containers.size()) return;
    const ContainerRec& cont = m.containers[cont_id];
    for (u32 i = 0; i < cont.entries_cnt; ++i) {
        validate_rule_templates(m, m.chld[cont.entries_off + i], rule_path,
                                match_type, valid_fields, has_concrete_match_type, diags);
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// LineIndex
// ---------------------------------------------------------------------------

void LineIndex::rebuild(std::string_view src) {
    line_starts_.clear();
    line_starts_.push_back(0);
    total_len_ = static_cast<u32>(src.size());
    for (u32 i = 0; i < total_len_; ++i) {
        if (src[i] == '\n') line_starts_.push_back(i + 1);
    }
}

u32 LineIndex::offset_of(Position pos) const {
    if (line_starts_.empty()) return 0;
    u32 line = std::min<u32>(pos.line, static_cast<u32>(line_starts_.size() - 1));
    u32 start = line_starts_[line];
    u32 line_end = (line + 1 < line_starts_.size()) ? line_starts_[line + 1] : total_len_;
    return std::min<u32>(start + pos.character, line_end);
}

Position LineIndex::position_of(u32 byte_offset) const {
    if (line_starts_.empty()) return {0, 0};
    u32 off = std::min<u32>(byte_offset, total_len_);
    auto it = std::upper_bound(line_starts_.begin(), line_starts_.end(), off);
    u32 line = (it == line_starts_.begin())
                   ? 0
                   : static_cast<u32>(std::distance(line_starts_.begin(), it) - 1);
    return {line, off - line_starts_[line]};
}

namespace {

Range range_for_entry(const OpenDoc& doc, u32 entry_id) {
    if (entry_id == 0 || entry_id >= doc.model.entries.size()) return {};
    u32 sp_id = doc.model.entries[entry_id].span;
    if (sp_id == 0 || sp_id >= doc.model.spans.size()) return {};
    const Span& sp = doc.model.spans[sp_id];
    Position st = doc.line_index.position_of(sp.offset);
    Position en = doc.line_index.position_of(sp.offset + (sp.length > 0 ? sp.length : 1));
    return {st, en};
}

Range range_for_path(const OpenDoc& doc, std::string_view canonical_path) {
    const auto* gn = doc.sema_res.graph.find_node(canonical_path);
    if (!gn) return {};
    return range_for_entry(doc, gn->entry_id);
}

std::string metadata_path(const Model& m, std::string_view name) {
    if (name.starts_with('/') || !m.package_ref) return "!" + std::string(name);
    return "!" + m.format_ref(m.package_ref) + "/" + std::string(name);
}

Range metadata_name_range(const OpenDoc& doc, u32 ref) {
    const auto& model = doc.model;
    const auto& r = model.refs[ref];
    if (!r.parts_cnt || !r.span || r.span >= model.spans.size()) return {};
    const auto span = model.spans[r.span];
    const auto end = span.offset + span.length;
    const auto token = std::lower_bound(doc.lex.tokens.begin(), doc.lex.tokens.end(), end,
        [](const text::Token& item, u32 pos) { return item.offset < pos; });
    if (token == doc.lex.tokens.begin()) return {};
    return {doc.line_index.position_of((token - 1)->offset), doc.line_index.position_of(end)};
}

u32 metadata_ref_at(const Model& m, u32 offset) {
    auto contains = [&](u32 ref) {
        if (!ref || !m.refs[ref].span) return false;
        const auto span = m.spans[m.refs[ref].span];
        return offset >= span.offset && offset <= span.offset + span.length;
    };
    for (u32 id : m.metadata_decls) if (contains(m.entries[id].head)) return m.entries[id].head;
    for (const auto& mount : m.mounts) if (mount.is_ref && contains(mount.path)) return mount.path;
    return kNullId;
}

bool in_metadata_list(const OpenDoc& doc, size_t before) {
    using K = text::TokKind;
    const auto& tokens = doc.lex.tokens;
    auto end = std::lower_bound(tokens.begin(), tokens.end(), before,
        [](const text::Token& token, size_t pos) { return token.offset < pos; });
    if (end == tokens.begin()) return false;
    const auto previous = (end - 1)->kind;
    if (previous != K::LBracket && previous != K::Comma && previous != K::Newline) return false;
    size_t depth = 0;
    while (end != tokens.begin()) {
        --end;
        const auto k = end->kind;
        if (k == K::RBracket || k == K::RBrace || k == K::RParen) ++depth;
        if (k != K::LBracket && k != K::LBrace && k != K::LParen) continue;
        if (depth) { --depth; continue; }
        if (k != K::LBracket || end == tokens.begin()) return false;
        return (end - 1)->kind == K::Hash || ((end - tokens.begin()) >= 3 &&
            (end - 1)->kind == K::Equals && (end - 3)->kind == K::Bang);
    }
    return false;
}

bool is_ident_char(char c) {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) || c == '_' || c == '.' || c == '/';
}

std::string extract_word_at(std::string_view src, u32 offset) {
    if (src.empty()) return "";
    u32 pos = std::min<u32>(offset, static_cast<u32>(src.size()));
    u32 start = pos;
    while (start > 0 && (is_ident_char(src[start - 1]) || src[start - 1] == '#')) --start;
    u32 end = pos;
    while (end < src.size() && (is_ident_char(src[end]) || src[end] == '#')) ++end;
    return std::string(src.substr(start, end - start));
}

const sema::GraphNode* find_innermost_node_at(const OpenDoc& doc, u32 byte_offset) {
    const sema::GraphNode* best = nullptr;
    u32 best_len = 0xFFFFFFFFu;
    for (u32 i = 1; i < doc.sema_res.graph.nodes.size(); ++i) {
        const auto& gn = doc.sema_res.graph.nodes[i];
        if (gn.entry_id == 0 || gn.entry_id >= doc.model.entries.size()) continue;
        u32 sp_id = doc.model.entries[gn.entry_id].span;
        if (sp_id == 0 || sp_id >= doc.model.spans.size()) continue;
        const Span& sp = doc.model.spans[sp_id];
        if (sp.offset <= byte_offset && byte_offset <= sp.offset + sp.length) {
            if (sp.length <= best_len) {
                best_len = sp.length;
                best = &gn;
            }
        }
    }
    return best;
}

}  // namespace

DocumentSession::DocumentSession()
    : profile_(profile::ProfileIndex::with_bootstrap()) {}

bool DocumentSession::load_profile_text(std::string_view src,
                                        std::vector<profile::ProfileDiag>& diags) {
    const std::string cache_key = hex_u64(xxh3_64(src));
    profile::LoadOptions opts;
    opts.allow_bootstrap_redefine = true;

    if (cache_.enabled()) {
        Model cached;
        if (cache_.load_preamble(cache_key, cached)) {
            std::vector<profile::ProfileDiag> cached_diags;
            const bool ok = profile_.load_model(cached, cached_diags, opts);
            const bool valid = profile_.validate(cached_diags);
            if (ok && valid) return true;
            // Cached preamble did not load in this context: fall through to text.
        }
    }

    auto parsed = text::parse_text(src);
    if (parsed.diags.has_errors()) {
        for (const auto& d : parsed.diags.items) {
            diags.push_back({d.code, d.message});
        }
        return false;
    }
    bool ok = profile_.load_model(parsed.model, diags, opts);
    bool valid = profile_.validate(diags);
    if (ok && valid && cache_.enabled()) {
        (void)cache_.store_preamble(cache_key, parsed.model);
    }
    return ok && valid;
}

bool DocumentSession::generations_match(const OpenDoc& doc) const {
    return doc.analyzed_profile_gen == profile_.generation() &&
           doc.analyzed_validator_gen == validators_.generation() &&
           doc.analyzed_rule_gen == rules_.generation();
}

void DocumentSession::reanalyze_doc(OpenDoc& doc) const {
    doc.lsp_diags.clear();
    const double t0 = now_ms();
    sema::SemaEntryCache* sema_cache =
        sema_cache_enabled_ ? &doc.sema_cache : nullptr;
    const std::vector<u64>* root_hashes =
        sema_cache_enabled_ ? &doc.root_hashes : nullptr;
    doc.sema_res = sema::analyze(doc.model, profile_, eval_ctx_, &workspace_, &validators_,
                                 sema_cache, root_hashes);
    const double t1 = now_ms();
    doc.preview_ctx.emplace(rules_.run(doc.model, profile_, doc.sema_res, rules::Stage::R2_Preview));
    const double t2 = now_ms();
    stats_.last_sema_ms = t1 - t0;
    stats_.last_rules_ms = t2 - t1;
    stats_.total_sema_ms += t1 - t0;
    stats_.total_rules_ms += t2 - t1;
    ++stats_.analysis_calls;

    // Validate declarative Rule `.` templates & warn on keyword-like `self`
    for (const auto& gn : doc.sema_res.graph.nodes) {
        if (gn.type_name != "Rule") continue;
        if (gn.entry_id >= doc.model.entries.size()) continue;
        std::string match = find_child_string(doc.model, gn.entry_id, "match");
        std::unordered_set<std::string> valid_fields;
        bool concrete = false;
        if (!match.empty() && match[0] != '@' && match.rfind("trait:", 0) != 0) {
            if (profile_.find_type(match) != nullptr) {
                concrete = true;
                for (const auto& f : profile_.resolve_fields(match)) {
                    valid_fields.insert(f.name);
                }
            }
        }
        validate_rule_templates(doc.model, gn.entry_id, gn.canonical_path,
                                match, valid_fields, concrete, doc.lsp_diags);
    }

    doc.model_hash = workspace_.document_model_hash(doc.uri);
    doc.analyzed_profile_gen = profile_.generation();
    doc.analyzed_validator_gen = validators_.generation();
    doc.analyzed_rule_gen = rules_.generation();
    doc.dirty = false;
    ++stats_.reanalyzed_docs;
}

OpenDoc* DocumentSession::ensure_analyzed(const std::string& uri) const {
    auto it = docs_.find(uri);
    if (it == docs_.end()) return nullptr;
    OpenDoc& doc = it->second;
    if (doc.dirty || !generations_match(doc)) {
        bool was_dirty = doc.dirty;
        reanalyze_doc(doc);
        if (was_dirty) ++stats_.lazy_reanalyzed_dependents;
    }
    return &doc;
}

void DocumentSession::mark_dependents_dirty(const std::vector<std::string>& dep_uris) {
    for (const auto& dep_uri : dep_uris) {
        if (auto it = docs_.find(dep_uri); it != docs_.end()) {
            if (!it->second.dirty) {
                it->second.dirty = true;
                ++stats_.invalidated_dependents;
            }
        }
    }
}

void DocumentSession::open_document(const std::string& uri, std::string src) {
    const double p0 = now_ms();
    auto parsed = text::parse_text(src);
    const double p1 = now_ms();
    stats_.last_parse_ms = p1 - p0;
    stats_.total_parse_ms += p1 - p0;
    ++stats_.parse_calls;
    open_model_document(uri, std::move(parsed.model), std::move(parsed.diags), std::move(src));
}

ProjectScanStats DocumentSession::scan_project(const std::string& root) {
    ProjectScanStats ps;
    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || ec) return ps;

    struct Info {
        std::filesystem::path path;
        std::string uri;
        u64 size = 0;
        u64 mtime = 0;
        u64 content_hash = 0;
    };
    std::vector<Info> infos;
    for (auto it = std::filesystem::recursive_directory_iterator(
             root, std::filesystem::directory_options::skip_permission_denied, ec);
         it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        const auto& p = it->path();
        if (!it->is_regular_file(ec) || ec) continue;
        if (p.extension() != ".vsl") continue;
        const std::string name = p.filename().string();
        if (!name.empty() && name[0] == '.') continue;
        if (p.string().find("/.vslcache/") != std::string::npos) continue;
        Info info;
        info.path = p;
        info.uri = "file://" + p.string();
        if (!stat_file(p.string(), info.size, info.mtime)) continue;
        std::string text;
        if (!read_file_text(p.string(), text)) continue;
        info.content_hash = xxh3_64(text);
        infos.push_back(std::move(info));
    }
    std::sort(infos.begin(), infos.end(),
              [](const Info& a, const Info& b) { return a.path.string() < b.path.string(); });

    std::string manifest;
    manifest.reserve(infos.size() * 48 + 16);
    manifest += "VSLSCAN1\n";
    for (const auto& info : infos) {
        manifest += info.path.string();
        manifest.push_back('\0');
        manifest += hex_u64(info.content_hash);
        manifest.push_back('\n');
    }
    const std::string project_key = hex_u64(xxh3_64(manifest));

    if (cache_.enabled() && docs_.empty()) {
        sema::WorkspaceSnapshot snap;
        if (cache_.load_project_snapshot(project_key, snap)) {
            workspace_.restore(snap);
            ps.snapshot_hit = true;
            for (const auto& info : infos) {
                FileStamp st;
                st.path = info.path.string();
                st.size = info.size;
                st.mtime_ns = info.mtime;
                st.content_hash = info.content_hash;
                st.valid = true;
                // Model hash is optional here; the snapshot keeps it per doc.
                for (const auto& d : snap.docs) {
                    if (d.doc_id == info.uri) {
                        st.model_hash = d.model_hash;
                        break;
                    }
                }
                files_[info.uri] = std::move(st);
                ++ps.files;
            }
            return ps;
        }
    }

    ProjectCache::Bundle bundle;
    const bool bundle_ready = cache_.enabled() && cache_.open_bundle(project_key, bundle);
    if (bundle_ready) ps.bundle_hit = true;

    for (const auto& info : infos) {
        if (docs_.find(info.uri) != docs_.end()) {
            ++ps.skipped_open;
            continue;
        }
        std::string text;
        if (!read_file_text(info.path.string(), text)) continue;
        const std::string key = hex_u64(info.content_hash);

        Model model;
        text::Diags syntax_diags;
        bool hit = false;
        if (bundle_ready && bundle.load(key, model)) {
            if (model.source.empty()) model.source = text;
            hit = true;
            ++ps.cache_hits;
        } else if (cache_.enabled()) {
            std::string cached_src;
            if (cache_.load(key, model, &cached_src)) {
                if (cached_src.empty()) cached_src = text;
                model.source = std::move(cached_src);
                hit = true;
                ++ps.cache_hits;
            }
        }
        if (!hit) {
            auto parsed = text::parse_text(text);
            model = std::move(parsed.model);
            syntax_diags = std::move(parsed.diags);
            ++ps.parsed;
            if (cache_.enabled() && !syntax_diags.has_errors()) {
                (void)cache_.store(key, model, text);
            }
        }

        const auto hashes = compute_hashes(model);
        std::vector<u64> roots;
        roots.reserve(model.root_entries.size());
        for (u32 eid : model.root_entries) {
            roots.push_back(eid < hashes.entry_hashes.size() ? hashes.entry_hashes[eid] : 0);
        }
        (void)workspace_.update_document_hashed(info.uri, model, hashes.model_hash, roots);

        FileStamp st;
        st.path = info.path.string();
        st.size = info.size;
        st.mtime_ns = info.mtime;
        st.content_hash = info.content_hash;
        st.model_hash = hashes.model_hash;
        st.valid = true;
        files_[info.uri] = std::move(st);
        ++ps.files;
    }

    if (cache_.enabled() && docs_.empty()) {
        std::vector<std::string> hashes;
        hashes.reserve(infos.size());
        for (const auto& info : infos) hashes.push_back(hex_u64(info.content_hash));
        (void)cache_.store_bundle(project_key, hashes);
        (void)cache_.store_project_snapshot(project_key, workspace_.snapshot());
    }
    return ps;
}

void DocumentSession::open_document_cached(const std::string& uri, std::string src) {
    if (cache_.enabled()) {
        Model cached;
        std::string cached_src;
        const u64 content_hash = xxh3_64(src);
        if (cache_.load(hex_u64(content_hash), cached, &cached_src)) {
            if (cached_src.empty()) cached_src = src;
            open_model_document(uri, std::move(cached), {}, std::move(cached_src));
            return;
        }
    }
    open_document(uri, std::move(src));
}

void DocumentSession::open_model_document(const std::string& uri, Model model,
                                          text::Diags syntax_diags, std::string source) {
    OpenDoc& doc = docs_[uri];
    doc.uri = uri;
    doc.source = source.empty() ? model.source : std::move(source);
    const double li0 = now_ms();
    doc.line_index.rebuild(doc.source);
    const double li1 = now_ms();
    doc.lex = text::tokenize(doc.source);
    const double lex1 = now_ms();
    stats_.last_line_index_ms = li1 - li0;
    stats_.last_lex_ms = lex1 - li1;

    doc.model = std::move(model);
    if (doc.model.source.empty()) doc.model.source = doc.source;
    doc.syntax_diags = std::move(syntax_diags);
    const auto hashes = compute_hashes(doc.model);
    doc.root_hashes.clear();
    doc.root_hashes.reserve(doc.model.root_entries.size());
    for (u32 eid : doc.model.root_entries) {
        doc.root_hashes.push_back(eid < hashes.entry_hashes.size() ? hashes.entry_hashes[eid] : 0);
    }
    doc.model_hash = hashes.model_hash;
    doc.compacted_entries = doc.model.entries.size();
    auto upd = workspace_.update_document_hashed(doc.uri, doc.model, hashes.model_hash, doc.root_hashes);
    reanalyze_doc(doc);
    if (upd.export_changed) {
        mark_dependents_dirty(upd.invalidated_dependents);
    }
}

bool DocumentSession::open_file(const std::string& uri, const std::string& path) {
    u64 size = 0, mtime = 0;
    ++stats_.files_stat_checked;
    if (!stat_file(path, size, mtime)) return false;
    std::string text;
    if (!read_file_text(path, text)) return false;
    FileStamp st;
    st.path = path;
    st.size = size;
    st.mtime_ns = mtime;
    st.content_hash = xxh3_64(text);
    st.valid = true;

    bool cache_hit = false;
    if (cache_.enabled()) {
        Model cached;
        std::string cached_src;
        if (cache_.load(hex_u64(st.content_hash), cached, &cached_src)) {
            if (cached_src.empty()) cached_src = text;
            open_model_document(uri, std::move(cached), {}, std::move(cached_src));
            cache_hit = true;
        }
    }
    if (!cache_hit) {
        open_document(uri, std::move(text));
        if (cache_.enabled()) {
            const OpenDoc* d = find_document(uri);
            if (d && !d->syntax_diags.has_errors()) {
                (void)cache_.store(hex_u64(st.content_hash), d->model, d->source);
            }
        }
        ++stats_.files_parsed;
    }
    if (const OpenDoc* d = find_document(uri)) st.model_hash = d->model_hash;
    files_[uri] = std::move(st);
    return true;
}

void DocumentSession::note_file_path(const std::string& uri, const std::string& path) {
    if (path.empty()) return;
    auto& st = files_[uri];
    st.path = path;
}

bool DocumentSession::refresh_file_stamp(const std::string& uri) {
    auto it = files_.find(uri);
    if (it == files_.end() || it->second.path.empty()) return false;
    u64 size = 0, mtime = 0;
    ++stats_.files_stat_checked;
    if (!stat_file(it->second.path, size, mtime)) {
        it->second.disk_deleted = true;
        return false;
    }
    std::string text;
    if (!read_file_text(it->second.path, text)) return false;
    ++stats_.files_hash_checked;
    it->second.size = size;
    it->second.mtime_ns = mtime;
    it->second.content_hash = xxh3_64(text);
    it->second.valid = true;
    it->second.disk_deleted = false;
    if (const OpenDoc* d = find_document(uri)) it->second.model_hash = d->model_hash;
    return true;
}

bool DocumentSession::reload_file_if_changed(const std::string& uri, bool force_hash) {
    auto it = files_.find(uri);
    if (it == files_.end() || it->second.path.empty()) return false;
    FileStamp& st = it->second;
    u64 size = 0, mtime = 0;
    ++stats_.files_stat_checked;
    if (!stat_file(st.path, size, mtime)) {
        on_watched_file_deleted(uri);
        return false;
    }
    if (!force_hash && size == st.size && mtime == st.mtime_ns) {
        ++stats_.files_skipped;
        return false;
    }
    std::string text;
    if (!read_file_text(st.path, text)) return false;
    ++stats_.files_hash_checked;
    const u64 content_hash = xxh3_64(text);
    if (content_hash == st.content_hash && st.valid) {
        st.size = size;
        st.mtime_ns = mtime;
        st.disk_deleted = false;
        ++stats_.files_skipped;
        return false;
    }

    auto doc_it = docs_.find(uri);
    if (doc_it != docs_.end() && doc_it->second.dirty) {
        // Disk changed under an unsaved buffer: never overwrite the live buffer.
        st.disk_deleted = false;
        ++stats_.files_dirty_skipped;
        return false;
    }

    st.size = size;
    st.mtime_ns = mtime;
    st.content_hash = content_hash;
    st.valid = true;
    st.disk_deleted = false;

    bool cache_hit = false;
    if (cache_.enabled()) {
        Model cached;
        std::string cached_src;
        if (cache_.load(hex_u64(content_hash), cached, &cached_src)) {
            if (cached_src.empty()) cached_src = text;
            open_model_document(uri, std::move(cached), {}, std::move(cached_src));
            cache_hit = true;
        }
    }
    if (!cache_hit) {
        if (doc_it != docs_.end()) {
            update_document(uri, std::move(text), 1);
        } else {
            open_document(uri, std::move(text));
        }
        if (cache_.enabled()) {
            const OpenDoc* d = find_document(uri);
            if (d && !d->syntax_diags.has_errors()) {
                (void)cache_.store(hex_u64(content_hash), d->model, d->source);
            }
        }
        ++stats_.files_parsed;
    }
    if (const OpenDoc* d = find_document(uri)) st.model_hash = d->model_hash;
    return true;
}

void DocumentSession::on_watched_file_deleted(const std::string& uri) {
    auto it = files_.find(uri);
    if (it == files_.end()) return;
    auto doc_it = docs_.find(uri);
    if (doc_it != docs_.end() && doc_it->second.dirty) {
        it->second.disk_deleted = true;
        return;
    }
    if (doc_it != docs_.end()) close_document(uri);
    files_.erase(uri);
}

const FileStamp* DocumentSession::file_stamp(const std::string& uri) const {
    auto it = files_.find(uri);
    return it == files_.end() ? nullptr : &it->second;
}

bool DocumentSession::try_trivia_prefix(OpenDoc& doc, std::string_view new_src) {
    const std::string_view old_src = doc.source;
    if (old_src.empty() || new_src.empty() || doc.model.root_entries.empty()) return false;

    size_t p = 0;
    const size_t min_len = std::min(old_src.size(), new_src.size());
    while (p < min_len && old_src[p] == new_src[p]) ++p;
    size_t s = 0;
    while (s < old_src.size() - p && s < new_src.size() - p &&
           old_src[old_src.size() - 1 - s] == new_src[new_src.size() - 1 - s]) {
        ++s;
    }
    const size_t old_end = old_src.size() - s;
    const size_t new_end = new_src.size() - s;
    if (p > old_end || p > new_end) return false;

    size_t first_root = old_src.size();
    for (u32 eid : doc.model.root_entries) {
        if (eid >= doc.model.entries.size()) return false;
        const u32 sid = doc.model.entries[eid].span;
        if (sid == 0 || sid >= doc.model.spans.size()) return false;
        const Span& sp = doc.model.spans[sid];
        if (sp.length == 0) return false;
        first_root = std::min<size_t>(first_root, sp.offset);
    }
    if (first_root == old_src.size()) return false;
    if (old_end > first_root) return false;

    if (!is_trivia_text(old_src.substr(p, old_end - p)) ||
        !is_trivia_text(new_src.substr(p, new_end - p))) {
        return false;
    }
    if (old_end == p && new_end == p) return false;

    const std::ptrdiff_t delta = static_cast<std::ptrdiff_t>(new_src.size()) -
                                 static_cast<std::ptrdiff_t>(old_src.size());
    const std::ptrdiff_t line_delta = static_cast<std::ptrdiff_t>(
                                          count_newlines(new_src, p, new_end)) -
                                      static_cast<std::ptrdiff_t>(
                                          count_newlines(old_src, p, old_end));
    for (auto& sp : doc.model.spans) {
        if (sp.offset >= old_end) {
            sp.offset = static_cast<u32>(static_cast<std::ptrdiff_t>(sp.offset) + delta);
            sp.line = static_cast<u32>(static_cast<std::ptrdiff_t>(sp.line) + line_delta);
        }
    }
    const u32 old_end_line = 1 + static_cast<u32>(count_newlines(old_src, 0, old_end));
    for (auto& d : doc.syntax_diags.items) {
        if (d.line > old_end_line) {
            d.line = static_cast<u32>(static_cast<std::ptrdiff_t>(d.line) + line_delta);
        }
    }
    doc.model.source = std::string(new_src);
    return true;
}

bool DocumentSession::incremental_reparse(OpenDoc& doc, std::string_view new_src,
                                          Model& out_model, text::Diags& out_diags,
                                          std::vector<u64>& out_root_hashes,
                                          u64& out_model_hash) {
    const Model& old = doc.model;
    const std::string_view old_src = doc.source;
    if (old.root_entries.empty() || old_src.empty() || new_src.empty()) return false;
    if (doc.root_hashes.size() != old.root_entries.size()) return false;

    // 1. Common prefix/suffix gives one contiguous changed byte range.
    size_t p = 0;
    const size_t min_len = std::min(old_src.size(), new_src.size());
    while (p < min_len && old_src[p] == new_src[p]) ++p;
    size_t s = 0;
    while (s < old_src.size() - p && s < new_src.size() - p &&
           old_src[old_src.size() - 1 - s] == new_src[new_src.size() - 1 - s]) {
        ++s;
    }
    const size_t old_end = old_src.size() - s;
    if (p == 0 || old_end <= p) return false;  // frame/insertion edge: full parse

    auto root_span = [&](u32 eid) -> std::optional<Span> {
        if (eid >= old.entries.size()) return {};
        const u32 sid = old.entries[eid].span;
        if (sid == 0 || sid >= old.spans.size()) return {};
        const Span& sp = old.spans[sid];
        if (sp.length == 0) return {};
        return sp;
    };

    // 2. Find the contiguous root-entry range intersecting [p, old_end).
    int first = -1, last = -1;
    for (size_t i = 0; i < old.root_entries.size(); ++i) {
        const auto sp = root_span(old.root_entries[i]);
        if (!sp) return false;
        const size_t b = sp->offset;
        const size_t e = b + sp->length;
        if (b < old_end && e > p) {
            if (first < 0) first = static_cast<int>(i);
            last = static_cast<int>(i);
        }
    }
    if (first < 0 || last < 0) return false;

    auto line_begin = [](std::string_view src, size_t off) {
        off = std::min(off, src.size());
        while (off > 0 && src[off - 1] != '\n') --off;
        return off;
    };
    auto line_after = [](std::string_view src, size_t off) {
        off = std::min(off, src.size());
        while (off < src.size() && src[off] != '\n') ++off;
        if (off < src.size()) ++off;
        return off;
    };
    auto count_nl = [](std::string_view src, size_t b, size_t e) {
        size_t n = 0;
        for (size_t i = b; i < e && i < src.size(); ++i) {
            if (src[i] == '\n') ++n;
        }
        return n;
    };
    auto line_at = [&](std::string_view src, size_t off) {
        return static_cast<u32>(count_nl(src, 0, off) + 1);
    };

    const auto fs = root_span(old.root_entries[static_cast<size_t>(first)]);
    const auto ls = root_span(old.root_entries[static_cast<size_t>(last)]);
    const size_t old_frag_start = line_begin(old_src, fs->offset);
    const size_t old_frag_end = line_after(old_src, ls->offset + ls->length);
    if (old_frag_start > p || old_frag_end < old_end) return false;
    for (u32 eid : old.metadata_decls) {
        const auto sp = root_span(eid);
        if (!sp || (sp->offset < old_frag_end && sp->offset + sp->length > old_frag_start)) return false;
    }

    const std::ptrdiff_t delta = static_cast<std::ptrdiff_t>(new_src.size()) -
                                 static_cast<std::ptrdiff_t>(old_src.size());
    const std::ptrdiff_t new_frag_end_signed = static_cast<std::ptrdiff_t>(old_frag_end) + delta;
    if (new_frag_end_signed < static_cast<std::ptrdiff_t>(old_frag_start) ||
        new_frag_end_signed > static_cast<std::ptrdiff_t>(new_src.size())) {
        return false;
    }
    const size_t new_frag_start = old_frag_start;
    const size_t new_frag_end = static_cast<size_t>(new_frag_end_signed);
    const std::string_view frag_src = new_src.substr(new_frag_start, new_frag_end - new_frag_start);

    // 3. Parse only the fragment; never let it carry frames/package declarations.
    auto frag = text::parse_text(frag_src);
    if (frag.diags.has_errors() || frag.model.root_entries.empty()) return false;
    if (frag.model.package_ref != kNullId || !frag.model.usings.empty() || !frag.model.metadata_decls.empty()) return false;

    std::vector<u64> frag_hashes;
    frag_hashes.reserve(frag.model.root_entries.size());
    for (u32 eid : frag.model.root_entries) frag_hashes.push_back(hash_entry(frag.model, eid));

    // 4. Validate before moving the old model; after this point everything is safe.
    const u32 old_start_line = line_at(old_src, old_frag_start);
    const u32 new_start_line = line_at(new_src, new_frag_start);
    const std::ptrdiff_t line_delta = static_cast<std::ptrdiff_t>(
                                          count_nl(new_src, new_frag_start, new_frag_end)) -
                                      static_cast<std::ptrdiff_t>(
                                          count_nl(old_src, old_frag_start, old_frag_end));

    // Shift the fragment's spans into the full document's coordinate space.
    for (auto& sp : frag.model.spans) {
        sp.offset += static_cast<u32>(new_frag_start);
        sp.line += new_start_line - 1;
    }

    Model nm = std::move(doc.model);
    // Shift spans after the replaced range by the byte/line delta.
    for (auto& sp : nm.spans) {
        if (sp.offset >= old_frag_end) {
            sp.offset = static_cast<u32>(static_cast<std::ptrdiff_t>(sp.offset) + delta);
            sp.line = static_cast<u32>(static_cast<std::ptrdiff_t>(sp.line) + line_delta);
        }
    }

    std::vector<u32> new_roots;
    new_roots.reserve(frag.model.root_entries.size());
    for (u32 eid : frag.model.root_entries) {
        new_roots.push_back(nm.clone_entry_from(frag.model, eid));
    }
    auto& roots = nm.root_entries;
    roots.erase(roots.begin() + first, roots.begin() + last + 1);
    roots.insert(roots.begin() + first, new_roots.begin(), new_roots.end());
    std::vector<u64> new_hashes = doc.root_hashes;
    new_hashes.erase(new_hashes.begin() + first, new_hashes.begin() + last + 1);
    new_hashes.insert(new_hashes.begin() + first, frag_hashes.begin(), frag_hashes.end());
    u64 new_model_hash = 0;
    if (!hash_model_with_roots(nm, new_hashes, new_model_hash)) return false;
    nm.source = std::string(new_src);

    // Rebuild syntax diagnostics: keep outside the replaced lines, shift the rest.
    out_diags.items.clear();
    const u32 old_end_line = old_start_line +
                             static_cast<u32>(count_nl(old_src, old_frag_start, old_frag_end));
    for (const auto& d : doc.syntax_diags.items) {
        text::Diag nd = d;
        if (nd.line > old_end_line) {
            nd.line = static_cast<u32>(static_cast<std::ptrdiff_t>(nd.line) + line_delta);
            out_diags.items.push_back(std::move(nd));
        } else if (nd.line < old_start_line) {
            out_diags.items.push_back(std::move(nd));
        }
    }
    for (auto d : frag.diags.items) {
        d.line += new_start_line - 1;
        out_diags.items.push_back(std::move(d));
    }

    out_root_hashes = std::move(new_hashes);
    out_model_hash = new_model_hash;
    out_model = std::move(nm);
    return true;
}

void DocumentSession::update_document(const std::string& uri, std::string new_src, u32 changed_line) {
    auto it = docs_.find(uri);
    if (it == docs_.end()) {
        open_document(uri, std::move(new_src));
        return;
    }
    ++stats_.total_updates;
    OpenDoc& doc = it->second;
    const double u0 = now_ms();

    if (try_trivia_prefix(doc, new_src)) {
        doc.source = std::move(new_src);
        const double li0 = now_ms();
        doc.line_index.rebuild(doc.source);
        const double li1 = now_ms();
        doc.lex = text::rescan_from_line(std::move(doc.lex), doc.source, 1);
        const double lex1 = now_ms();
        stats_.last_line_index_ms = li1 - li0;
        stats_.last_lex_ms = lex1 - li1;
        stats_.last_parse_ms = 0.0;
        stats_.last_workspace_ms = 0.0;
        ++stats_.trivia_only_updates;
        ++stats_.skipped_unchanged_docs;
        stats_.last_update_ms = now_ms() - u0;
        return;
    }

    const double p0 = now_ms();
    Model parsed_model;
    text::Diags parsed_diags;
    std::vector<u64> parsed_root_hashes;
    u64 parsed_model_hash = 0;
    const bool incremental = incremental_reparse(doc, new_src, parsed_model, parsed_diags,
                                                 parsed_root_hashes, parsed_model_hash);
    if (!incremental) {
        auto parsed = text::parse_text(new_src);
        parsed_model = std::move(parsed.model);
        parsed_diags = std::move(parsed.diags);
        const auto hashes = compute_hashes(parsed_model);
        parsed_root_hashes.reserve(parsed_model.root_entries.size());
        for (u32 eid : parsed_model.root_entries) {
            parsed_root_hashes.push_back(eid < hashes.entry_hashes.size() ? hashes.entry_hashes[eid] : 0);
        }
        parsed_model_hash = hashes.model_hash;
        ++stats_.full_parses;
    } else {
        ++stats_.incremental_parses;
    }
    const double p1 = now_ms();
    stats_.last_parse_ms = p1 - p0;
    stats_.total_parse_ms += p1 - p0;
    ++stats_.parse_calls;

    doc.source = std::move(new_src);
    const double li0 = now_ms();
    doc.line_index.rebuild(doc.source);
    const double li1 = now_ms();
    doc.lex = text::rescan_from_line(std::move(doc.lex), doc.source, changed_line);
    const double lex1 = now_ms();
    stats_.last_line_index_ms = li1 - li0;
    stats_.last_lex_ms = lex1 - li1;

    const bool syntax_same = (parsed_diags.items.size() == doc.syntax_diags.items.size()) &&
                             !parsed_diags.has_errors() && !doc.syntax_diags.has_errors();
    doc.model = std::move(parsed_model);
    doc.syntax_diags = std::move(parsed_diags);
    doc.root_hashes = std::move(parsed_root_hashes);
    doc.model_hash = parsed_model_hash;

    if (incremental) {
        const size_t threshold = std::max<size_t>(256, doc.compacted_entries / 4);
        if (doc.model.entries.size() > doc.compacted_entries + threshold) {
            doc.model = doc.model.compact();
            doc.compacted_entries = doc.model.entries.size();
            ++stats_.compactions;
        }
    } else {
        doc.compacted_entries = doc.model.entries.size();
    }

    const double w0 = now_ms();
    auto upd = workspace_.update_document_hashed(doc.uri, doc.model, parsed_model_hash,
                                                 doc.root_hashes);
    const double w1 = now_ms();
    stats_.last_workspace_ms = w1 - w0;

    if (!upd.model_changed && syntax_same && generations_match(doc) && !doc.dirty) {
        // Fast path 1: identical L0 Merkle hash (comment/whitespace-only edit) -> 0 L3/L4 work!
        ++stats_.skipped_unchanged_docs;
        stats_.last_update_ms = now_ms() - u0;
        return;
    }

    // P0: do not run L3/L4 here. The document is dirty; request/diagnostics/sync pull it.
    doc.dirty = true;

    if (!upd.export_changed) {
        // Fast path 2: export-signature early-cutoff -> downstream dependents stay clean!
        ++stats_.early_cutoff_updates;
    } else {
        mark_dependents_dirty(upd.invalidated_dependents);
    }
    stats_.last_update_ms = now_ms() - u0;
}

void DocumentSession::apply_text_changes(const std::string& uri, const std::vector<TextChange>& changes) {
    auto it = docs_.find(uri);
    if (it == docs_.end()) {
        if (!changes.empty()) open_document(uri, changes.back().text);
        return;
    }
    std::string buf = it->second.source;
    LineIndex li;
    li.rebuild(buf);
    u32 min_changed_line_1based = 0xFFFFFFFFu;
    bool line_index_dirty = false;

    for (const auto& ch : changes) {
        if (!ch.range.has_value()) {
            buf = ch.text;
            min_changed_line_1based = 1;
            line_index_dirty = true;
        } else {
            if (line_index_dirty) {
                li.rebuild(buf);
                line_index_dirty = false;
            }
            u32 s = li.offset_of(ch.range->start);
            u32 e = li.offset_of(ch.range->end);
            if (e < s) e = s;
            buf.replace(s, e - s, ch.text);
            min_changed_line_1based = std::min<u32>(min_changed_line_1based, ch.range->start.line + 1);
            line_index_dirty = true;
        }
    }
    if (min_changed_line_1based == 0xFFFFFFFFu) min_changed_line_1based = 1;
    update_document(uri, std::move(buf), min_changed_line_1based);
}

void DocumentSession::close_document(const std::string& uri) {
    auto deps = workspace_.remove_document(uri);
    docs_.erase(uri);
    mark_dependents_dirty(deps);
}

size_t DocumentSession::sync_dirty_documents() {
    size_t count = 0;
    for (auto& [_, doc] : docs_) {
        if (doc.dirty || !generations_match(doc)) {
            bool was_dirty = doc.dirty;
            reanalyze_doc(doc);
            if (was_dirty) ++stats_.lazy_reanalyzed_dependents;
            ++count;
        }
    }
    return count;
}

bool DocumentSession::is_dirty(std::string_view uri) const {
    auto it = docs_.find(std::string(uri));
    if (it == docs_.end()) return false;
    return it->second.dirty || !generations_match(it->second);
}

std::string DocumentSession::apply_delta(const std::string& uri, const Patch& patch) {
    auto it = docs_.find(uri);
    if (it == docs_.end()) throw std::runtime_error("DocumentSession: unknown uri " + uri);
    Model updated = apply_patch(it->second.model, patch);
    std::string text_out = text::print_model(updated);
    update_document(uri, text_out, 1);
    return text_out;
}

std::vector<DiagnosticItem> DocumentSession::syntax_diagnostics(const std::string& uri) const {
    std::vector<DiagnosticItem> out;
    auto it = docs_.find(uri);
    if (it == docs_.end()) return out;
    for (const auto& d : it->second.syntax_diags.items) {
        u32 l0 = d.line > 0 ? d.line - 1 : 0;
        u32 c0 = d.col > 0 ? d.col - 1 : 0;
        Range r{{l0, c0}, {l0, c0 + 1}};
        out.push_back({d.code, std::to_string(d.line) + ":" + std::to_string(d.col), d.message, r});
    }
    return out;
}

std::vector<DiagnosticItem> DocumentSession::diagnostics(const std::string& uri) const {
    std::vector<DiagnosticItem> out;
    const auto* doc = ensure_analyzed(uri);
    if (!doc) return out;
    for (const auto& d : doc->syntax_diags.items) {
        u32 l0 = d.line > 0 ? d.line - 1 : 0;
        u32 c0 = d.col > 0 ? d.col - 1 : 0;
        Range r{{l0, c0}, {l0, c0 + 1}};
        out.push_back({d.code, std::to_string(d.line) + ":" + std::to_string(d.col), d.message, r});
    }
    for (const auto& d : doc->sema_res.diags) {
        out.push_back({d.code, d.path, d.message, range_for_path(*doc, d.path)});
    }
    if (doc->preview_ctx) {
        for (const auto& d : doc->preview_ctx->diags) {
            out.push_back({d.code, d.origin_path, d.message, range_for_path(*doc, d.origin_path)});
        }
    }
    for (const auto& d : doc->lsp_diags) {
        DiagnosticItem item = d;
        item.range = range_for_path(*doc, d.location);
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<CompletionItem> DocumentSession::completions(const std::string& uri,
                                                         std::string_view canonical_path) const {
    std::vector<CompletionItem> out;
    const auto* doc = ensure_analyzed(uri);
    if (!doc) return out;
    const auto* gn = doc->sema_res.graph.find_node(canonical_path);
    if (!gn) return out;

    // 1. Static inherited fields from L2 Profile
    if (!gn->type_name.empty()) {
        for (const auto& f : profile_.resolve_fields(gn->type_name)) {
            out.push_back({f.name, f.type, "field"});
        }
    }
    // 2. Dynamic ports from L4 R2 Preview
    if (doc->preview_ctx) {
        if (auto it = doc->preview_ctx->preview_ports.find(gn->id);
            it != doc->preview_ctx->preview_ports.end()) {
            for (const auto& dp : it->second) {
                out.push_back({dp.name, dp.type, "preview (" + dp.provenance.rule_id + ")"});
            }
        }
    }
    // 3. Keyword-free `.` template & match pattern hints for declarative `Rule` entries
    if (gn->type_name == "Rule" && gn->entry_id < doc->model.entries.size()) {
        out.push_back({"${.name}", "string", "rule template: matched node name"});
        out.push_back({"${.type}", "string", "rule template: matched node type"});
        out.push_back({"${.path}", "string", "rule template: matched node canonical path"});
        out.push_back({".", "ref", "rule host ref: current matched node"});
        out.push_back({"${.item.name}", "string", "rule template: each-loop item name"});
        out.push_back({"${.item.type}", "string", "rule template: each-loop item type"});
        out.push_back({"${.item.dir}", "string", "rule template: each-loop item dir"});

        std::string match = find_child_string(doc->model, gn->entry_id, "match");
        if (!match.empty() && match[0] != '@' && match.rfind("trait:", 0) != 0 &&
            profile_.find_type(match) != nullptr) {
            for (const auto& f : profile_.resolve_fields(match)) {
                out.push_back({"${." + f.name + "}", f.type, "rule template: field of " + match});
            }
        }
        for (const auto& [_, tdef] : profile_.traits) {
            out.push_back({"trait:" + tdef.name, "match", "rule match pattern (trait)"});
        }
        for (const auto& [_, tydef] : profile_.types) {
            if (tydef.kind == profile::TypeKind::Decorator) {
                out.push_back({"@" + tydef.name, "match", "rule match pattern (decorator)"});
            }
        }
    }
    return out;
}

std::optional<HoverInfo> DocumentSession::hover(const std::string& uri,
                                                std::string_view canonical_path) const {
    const auto* doc = ensure_analyzed(uri);
    if (!doc) return std::nullopt;
    const auto* gn = doc->sema_res.graph.find_node(canonical_path);
    if (!gn) return std::nullopt;
    HoverInfo info;
    info.canonical_path = gn->canonical_path;
    info.type_name = gn->type_name;
    if (auto it = doc->sema_res.evaluated.find(gn->canonical_path);
        it != doc->sema_res.evaluated.end()) {
        info.evaluated_value = it->second.to_string();
    }
    if (auto it = doc->sema_res.materialized_fields.find(gn->canonical_path);
        it != doc->sema_res.materialized_fields.end()) {
        info.materialized_fields = it->second;
    }
    return info;
}

std::optional<std::string> DocumentSession::definition(const std::string& uri,
                                                       std::string_view canonical_path) const {
    const auto* doc = ensure_analyzed(uri);
    if (!doc) return std::nullopt;
    if (auto it = doc->sema_res.resolved_targets.find(std::string(canonical_path));
        it != doc->sema_res.resolved_targets.end()) {
        return it->second;
    }
    return std::nullopt;
}

const OpenDoc* DocumentSession::find_document(const std::string& uri) const {
    auto it = docs_.find(uri);
    return it == docs_.end() ? nullptr : &it->second;
}

std::vector<CompletionItem> DocumentSession::completions_at(const std::string& uri, Position pos) const {
    std::vector<CompletionItem> out;
    const auto* doc = ensure_analyzed(uri);
    if (!doc) return out;

    const u32 off = doc->line_index.offset_of(pos);
    std::string_view src(doc->source);
    std::string_view before = src.substr(0, std::min<size_t>(off, src.size()));

    // Extract partial prefix being typed right before cursor
    size_t pstart = before.size();
    while (pstart > 0 && is_ident_char(before[pstart - 1])) --pstart;
    std::string_view prefix = before.substr(pstart);

    size_t tpos = pstart;
    while (tpos > 0 && (before[tpos - 1] == ' ' || before[tpos - 1] == '\t')) --tpos;
    std::string_view trig = before.substr(0, tpos);

    auto filter_push = [&](CompletionItem item) {
        if (prefix.empty() || item.label.rfind(prefix, 0) == 0 ||
            (prefix[0] == '.' && item.label.find(prefix) != std::string::npos)) {
            out.push_back(std::move(item));
        }
    };

    if (trig.ends_with(".#") || trig.ends_with("/#") || prefix.ends_with('.') || prefix.ends_with('/')) {
        const bool hash_typed = trig.ends_with('#');
        const auto sep = hash_typed ? trig.size() - 2 : before.size() - 1;
        auto begin = sep;
        while (begin && (is_ident_char(before[begin - 1]) || before[begin - 1] == '#')) --begin;
        std::string base(before.substr(begin, sep - begin));
        if (!base.empty()) {
            std::replace(base.begin(), base.end(), '.', '/');
            if (!base.starts_with('/')) {
                const auto pkg = doc->model.format_ref(doc->model.package_ref);
                base = pkg + "/" + base;
            }
            if (const auto* parent = doc->sema_res.graph.find_node(base)) {
                const auto body = doc->model.body_container_of(parent->entry_id);
                if (body && doc->model.containers[body].kind == ContainerKind::Bracket) {
                    const auto values = doc->model.container_entries(body);
                    for (size_t i = 0; i < values.size(); ++i) {
                        const auto label = std::to_string(i);
                        if (hash_typed && !label.starts_with(prefix)) continue;
                        out.push_back({hash_typed ? label : "#" + label, "Index", base + "/#" + label});
                    }
                    return out;
                }
            }
        }
    }

    // 1. Inside `${...}` template / eval expression
    if (trig.size() >= 2 && trig.substr(trig.size() - 2) == "${") {
        const sema::GraphNode* enc = find_innermost_node_at(*doc, off);
        const sema::GraphNode* rule_node = nullptr;
        for (const sema::GraphNode* cur = enc; cur != nullptr;) {
            if (cur->type_name == "Rule") { rule_node = cur; break; }
            if (cur->parent_node == 0 || cur->parent_node >= doc->sema_res.graph.nodes.size()) break;
            cur = &doc->sema_res.graph.nodes[cur->parent_node];
        }
        bool in_rule = (rule_node != nullptr) || (before.rfind(": Rule") != std::string_view::npos);
        if (in_rule || (!prefix.empty() && prefix[0] == '.')) {
            filter_push({".name", "string", "rule template: matched node name"});
            filter_push({".type", "string", "rule template: matched node type"});
            filter_push({".path", "string", "rule template: matched node canonical path"});
            filter_push({".item.name", "string", "rule template: each-loop item name"});
            filter_push({".item.type", "string", "rule template: each-loop item type"});
            filter_push({".item.dir", "string", "rule template: each-loop item dir"});
            if (rule_node && rule_node->entry_id < doc->model.entries.size()) {
                std::string match = find_child_string(doc->model, rule_node->entry_id, "match");
                if (!match.empty() && profile_.find_type(match) != nullptr) {
                    for (const auto& f : profile_.resolve_fields(match)) {
                        filter_push({"." + f.name, f.type, "rule template: field of " + match});
                    }
                }
            }
            return out;
        }
        // Normal `${ref}` eval: suggest visible symbols in current doc + project Workspace name index
        std::unordered_set<std::string> seen_cpaths;
        for (u32 i = 1; i < doc->sema_res.graph.nodes.size(); ++i) {
            const auto& gn = doc->sema_res.graph.nodes[i];
            if (!gn.name.empty() && gn.name[0] != '#') {
                seen_cpaths.insert(gn.canonical_path);
                filter_push({gn.name, gn.type_name, "symbol (" + gn.canonical_path + ")"});
            }
        }
        std::unordered_set<std::string> imported_pkgs;
        for (const auto& u : doc->model.usings) {
            if (u.ref != kNullId) imported_pkgs.insert(doc->model.format_ref(u.ref));
        }
        for (const auto* wsym : workspace_.search_symbols(prefix, 32)) {
            if (!wsym || seen_cpaths.count(wsym->canonical_path) > 0) continue;
            size_t sl = wsym->canonical_path.rfind('/');
            std::string sn = (sl == std::string::npos) ? wsym->canonical_path
                                                       : wsym->canonical_path.substr(sl + 1);
            bool imported = imported_pkgs.count(wsym->package) > 0;
            std::string detail = imported ? ("workspace (" + wsym->canonical_path + ")")
                                          : ("import from " + wsym->package);
            filter_push({sn, wsym->type_name, std::move(detail)});
        }
        return out;
    }

    // 2. After `using ` -> known packages in Workspace
    if (trig.size() >= 5 && trig.substr(trig.size() - 5) == "using") {
        filter_push({"/vsl/meta", "package", "builtin meta profile"});
        for (const auto& pkg : workspace_.known_packages()) {
            filter_push({pkg, "package", "workspace package"});
        }
        return out;
    }

    if (trig.ends_with('!')) {
        if (!in_metadata_list(*doc, trig.size() - 1)) return out;
        for (u32 eid : doc->model.metadata_decls) {
            filter_push({doc->model.format_ref(doc->model.entries[eid].head), "Metadata", "file metadata"});
        }
        return out;
    }

    if (trig.ends_with('#')) {
        if (!trig.ends_with(".#") && !trig.ends_with("/#"))
            filter_push({"[", "Metadata", "inline metadata list"});
        return out;
    }
    if (in_metadata_list(*doc, tpos)) {
        filter_push({"!", "Metadata", "reference metadata"});
        for (const auto& [_, tydef] : profile_.types) {
            if (tydef.kind == profile::TypeKind::Decorator) {
                filter_push({tydef.name, "Decorator", "profile decorator (" + tydef.qname + ")"});
            }
        }
        for (u32 eid : doc->model.metadata_decls) {
            filter_push({"!" + doc->model.format_ref(doc->model.entries[eid].head), "Metadata", "file metadata"});
        }
        return out;
    }

    // 5. After `:` -> all Types & scalars from Profile
    if (!trig.empty() && trig.back() == ':') {
        for (const auto& [_, tydef] : profile_.types) {
            filter_push({tydef.name, "Type", tydef.qname});
        }
        std::sort(out.begin(), out.end(),
                  [](const CompletionItem& a, const CompletionItem& b) { return a.label < b.label; });
        return out;
    }

    // 6. After `->` or `<-` -> flow/data target nodes
    if (trig.size() >= 2 && (trig.substr(trig.size() - 2) == "->" ||
                             trig.substr(trig.size() - 2) == "<-")) {
        for (u32 i = 1; i < doc->sema_res.graph.nodes.size(); ++i) {
            const auto& gn = doc->sema_res.graph.nodes[i];
            if (!gn.name.empty() && gn.name[0] != '#' && gn.parent_node == 0) {
                filter_push({gn.name, gn.type_name, "node (" + gn.canonical_path + ")"});
            }
        }
        return out;
    }

    // 7. Inside an enclosing typed node / Rule -> static Profile fields + L4 R2 Preview dynamic ports
    const auto* enc = find_innermost_node_at(*doc, off);
    if (enc) {
        for (auto& item : completions(uri, enc->canonical_path)) {
            filter_push(std::move(item));
        }
        return out;
    }

    // Fallback: top-level known types
    for (const auto& [_, tydef] : profile_.types) {
        filter_push({tydef.name, "Type", tydef.qname});
    }
    return out;
}

std::optional<HoverInfo> DocumentSession::hover_at(const std::string& uri, Position pos) const {
    const auto* doc = ensure_analyzed(uri);
    if (!doc) return std::nullopt;
    const u32 off = doc->line_index.offset_of(pos);
    if (metadata_ref_at(doc->model, off)) {
        if (auto definition = definition_at(uri, pos)) return HoverInfo{definition->canonical_path, "Metadata", {}, {}};
        return std::nullopt;
    }
    if (const auto* gn = find_innermost_node_at(*doc, off)) {
        return hover(uri, gn->canonical_path);
    }
    std::string word = extract_word_at(doc->source, off);
    if (!word.empty()) {
        for (u32 i = 1; i < doc->sema_res.graph.nodes.size(); ++i) {
            if (doc->sema_res.graph.nodes[i].name == word) {
                return hover(uri, doc->sema_res.graph.nodes[i].canonical_path);
            }
        }
    }
    return std::nullopt;
}

std::optional<DefinitionLocation> DocumentSession::definition_at(const std::string& uri, Position pos) const {
    const auto* doc = ensure_analyzed(uri);
    if (!doc) return std::nullopt;
    const u32 off = doc->line_index.offset_of(pos);
    if (const auto ref = metadata_ref_at(doc->model, off)) {
        const auto name = doc->model.format_ref(ref);
        const auto path = metadata_path(doc->model, name);
        const auto target = name.starts_with('/') ? workspace_.metadata_document(name) : uri;
        if (target.empty()) return std::nullopt;
        const auto* owner = find_document(target);
        if (!owner) return DefinitionLocation{target, {}, path};
        std::optional<DefinitionLocation> result;
        for (u32 eid : owner->model.metadata_decls) {
            const auto head = owner->model.entries[eid].head;
            if (metadata_path(owner->model, owner->model.format_ref(head)) != path) continue;
            if (result) return std::nullopt;
            result = DefinitionLocation{target, metadata_name_range(*owner, head), path};
        }
        return result;
    }

    auto resolve_target_path = [&](const std::string& target_cpath) -> std::optional<DefinitionLocation> {
        // Check local document first
        if (const auto* tnode = doc->sema_res.graph.find_node(target_cpath)) {
            return DefinitionLocation{uri, range_for_entry(*doc, tnode->entry_id), target_cpath};
        }
        // Check cross-file Workspace
        if (const auto* wsym = workspace_.find(target_cpath)) {
            Range r{};
            if (const auto* target_doc = ensure_analyzed(wsym->doc_id)) {
                r = range_for_path(*target_doc, target_cpath);
            }
            return DefinitionLocation{wsym->doc_id, r, target_cpath};
        }
        return std::nullopt;
    };

    if (const auto* gn = find_innermost_node_at(*doc, off)) {
        const auto& e = doc->model.entries[gn->entry_id];
        if (e.head && doc->model.refs[e.head].span) {
            const auto sp = doc->model.spans[doc->model.refs[e.head].span];
            if (off >= sp.offset && off < sp.offset + sp.length) return resolve_target_path(gn->canonical_path);
        }
        for (const auto& site : doc->model.entry_references(gn->entry_id)) {
            const auto& ref = doc->model.refs[site.ref_id];
            if (!ref.span || !ref.parts_cnt) continue;
            const auto sp = doc->model.spans[ref.span];
            if (off < sp.offset || off >= sp.offset + sp.length) continue;
            std::string path;
            if (!sema::LocalResolver(doc->model).resolve(gn->canonical_path, site.ref_id, path)) {
                if (ref.scope != RefScope::None && ref.scope != RefScope::Abs) break;
                std::string joined;
                for (const auto& part : sema::LocalResolver::ref_segments(doc->model, site.ref_id)) {
                    if (!joined.empty()) joined.push_back('/');
                    joined += part;
                }
                if (ref.scope == RefScope::Abs) path = "/" + joined;
                else {
                    std::vector<std::string> usings;
                    for (const auto& u : doc->model.usings) usings.push_back(doc->model.format_ref(u.ref));
                    if (const auto* sym = workspace_.find_via_usings(usings, joined)) path = sym->canonical_path;
                }
            }
            if (path.empty()) break;
            const auto& tokens = doc->lex.tokens;
            auto it = std::lower_bound(tokens.begin(), tokens.end(), off,
                [](const text::Token& tk, u32 offset) { return tk.offset < offset; });
            for (; it != tokens.end() && it->offset < sp.offset + sp.length; ++it) {
                using K = text::TokKind;
                if (it->offset > off && (it->kind == K::Ident || it->kind == K::QIdent || it->kind == K::Hash)) {
                    size_t pos = std::string::npos;
                    bool in_bt = false;
                    for (size_t k = 0; k < path.size(); ++k) {
                        if (path[k] == '`') in_bt = !in_bt;
                        else if (path[k] == '/' && !in_bt) pos = k;
                    }
                    if (pos == std::string::npos) break;
                    path.resize(pos);
                }
            }
            return resolve_target_path(path);
        }
        if (auto tgt = definition(uri, gn->canonical_path)) {
            if (auto loc = resolve_target_path(*tgt)) return loc;
        }
    }
    std::string word = extract_word_at(doc->source, off);
    if (!word.empty()) {
        for (u32 i = 1; i < doc->sema_res.graph.nodes.size(); ++i) {
            if (doc->sema_res.graph.nodes[i].name == word) {
                return DefinitionLocation{uri, range_for_entry(*doc, doc->sema_res.graph.nodes[i].entry_id),
                                          doc->sema_res.graph.nodes[i].canonical_path};
            }
        }
        std::vector<std::string> usings;
        for (const auto& u : doc->model.usings) {
            if (u.ref != kNullId) usings.push_back(doc->model.format_ref(u.ref));
        }
        if (const auto* wsym = workspace_.find_via_usings(usings, word)) {
            return resolve_target_path(wsym->canonical_path);
        }
    }
    return std::nullopt;
}

std::vector<WorkspaceSymbolItem> DocumentSession::workspace_symbols(std::string_view query,
                                                                    size_t limit) const {
    std::vector<WorkspaceSymbolItem> out;
    auto matches = workspace_.search_symbols(query, limit);
    out.reserve(matches.size());
    for (const auto* sym : matches) {
        if (!sym) continue;
        WorkspaceSymbolItem item;
        size_t slash = sym->canonical_path.rfind('/');
        item.name = (slash == std::string::npos) ? sym->canonical_path
                                                 : sym->canonical_path.substr(slash + 1);
        item.canonical_path = sym->canonical_path;
        item.container_package = sym->package;
        item.type_name = sym->type_name;
        item.uri = sym->doc_id;
        if (auto it = docs_.find(sym->doc_id); it != docs_.end()) {
            const auto* target_doc = ensure_analyzed(sym->doc_id);
            if (target_doc) item.range = range_for_path(*target_doc, sym->canonical_path);
        }
        out.push_back(std::move(item));
    }
    return out;
}

std::string DocumentSession::format_document(const std::string& uri) const {
    const auto* doc = ensure_analyzed(uri);
    if (!doc) return "";
    return text::format_preserving_comments(doc->source);
}

std::vector<u32> DocumentSession::semantic_tokens(const std::string& uri) const {
    std::vector<u32> encoded;
    const auto* doc = find_document(uri);
    if (!doc) return encoded;

    struct RawTok {
        u32 line = 0;   // 0-based
        u32 col = 0;    // 0-based
        u32 len = 0;
        u32 type = 0;
        u32 mods = 0;
    };
    std::vector<RawTok> raw;
    raw.reserve(doc->lex.tokens.size() + doc->lex.comments.size());

    // Legend:
    // 0=namespace, 1=type, 2=decorator, 3=property, 4=variable,
    // 5=string, 6=number, 7=operator, 8=comment, 9=keyword
    const auto& toks = doc->lex.tokens;
    std::unordered_set<u32> decorator_offsets;
    for (const auto& mount : doc->model.mounts) {
        if (mount.path && doc->model.refs[mount.path].span)
            decorator_offsets.insert(doc->model.spans[doc->model.refs[mount.path].span].offset);
    }
    int brace_depth = 0;
    bool in_header_path = false;  // after `package` or `using` until newline

    for (size_t i = 0; i < toks.size(); ++i) {
        const auto& tk = toks[i];
        if (tk.kind == text::TokKind::Eof) break;
        if (tk.kind == text::TokKind::Newline) {
            in_header_path = false;
            continue;
        }
        if (tk.kind == text::TokKind::LBrace) { ++brace_depth; continue; }
        if (tk.kind == text::TokKind::RBrace) { if (brace_depth > 0) --brace_depth; continue; }
        if (tk.length == 0) continue;

        u32 line0 = tk.line > 0 ? tk.line - 1 : 0;
        u32 col0 = tk.col > 0 ? tk.col - 1 : 0;

        auto prev_kind = (i > 0) ? toks[i - 1].kind : text::TokKind::Eof;
        auto next_kind = (i + 1 < toks.size()) ? toks[i + 1].kind : text::TokKind::Eof;

        switch (tk.kind) {
            case text::TokKind::Ident:
            case text::TokKind::QIdent: {
                u32 ttype = 4;  // default: variable
                if (brace_depth == 0 && (tk.text == "package" || tk.text == "using") &&
                    (prev_kind == text::TokKind::Eof || prev_kind == text::TokKind::Newline)) {
                    ttype = 9;  // structural header keyword
                    in_header_path = true;
                } else if (in_header_path) {
                    ttype = 0;  // namespace
                } else if (decorator_offsets.contains(tk.offset) || prev_kind == text::TokKind::Bang) {
                    ttype = 2;  // decorator / ref-mount
                } else if (prev_kind == text::TokKind::Colon || profile_.find_type(tk.text) != nullptr) {
                    ttype = 1;  // type
                } else if (brace_depth > 0 && next_kind == text::TokKind::Equals) {
                    ttype = 3;  // property (field assignment inside block)
                } else if (prev_kind == text::TokKind::Dot) {
                    ttype = 3;  // property / enum member
                } else {
                    ttype = 4;  // variable / entry name
                }
                raw.push_back({line0, col0, tk.length, ttype, 0});
                break;
            }
            case text::TokKind::String:
                raw.push_back({line0, col0, tk.length, 5, 0});
                break;
            case text::TokKind::Int:
            case text::TokKind::Float:
                raw.push_back({line0, col0, tk.length, prev_kind == text::TokKind::Bang ? 2u : 6u, 0});
                break;
            case text::TokKind::RArrow:
            case text::TokKind::LArrow:
            case text::TokKind::BiArrow:
            case text::TokKind::FatArrow:
            case text::TokKind::Hash:
            case text::TokKind::Bang:
            case text::TokKind::DollarLBrace:
                raw.push_back({line0, col0, tk.length, 7, 0});
                break;
            default:
                break;
        }
    }

    for (const auto& cm : doc->lex.comments) {
        if (cm.length == 0) continue;
        u32 line0 = cm.line > 0 ? cm.line - 1 : 0;
        u32 col0 = cm.col > 0 ? cm.col - 1 : 0;
        raw.push_back({line0, col0, cm.length, 8, 0});
    }

    std::sort(raw.begin(), raw.end(), [](const RawTok& a, const RawTok& b) {
        if (a.line != b.line) return a.line < b.line;
        return a.col < b.col;
    });

    encoded.reserve(raw.size() * 5);
    u32 prev_line = 0;
    u32 prev_col = 0;
    for (const auto& rt : raw) {
        u32 dline = rt.line - prev_line;
        u32 dcol = (dline == 0) ? (rt.col - prev_col) : rt.col;
        encoded.push_back(dline);
        encoded.push_back(dcol);
        encoded.push_back(rt.len);
        encoded.push_back(rt.type);
        encoded.push_back(rt.mods);
        prev_line = rt.line;
        prev_col = rt.col;
    }
    return encoded;
}

namespace {

bool find_ident_token_range(const OpenDoc& doc, u32 start_off, u32 end_off,
                            std::string_view ident, Range& out_range) {
    for (const auto& tk : doc.lex.tokens) {
        if (tk.kind != text::TokKind::Ident && tk.kind != text::TokKind::QIdent) continue;
        if (tk.offset < start_off) continue;
        if (tk.offset + tk.length > end_off) break;
        if (tk.text == ident) {
            out_range.start = doc.line_index.position_of(tk.offset);
            out_range.end = doc.line_index.position_of(tk.offset + tk.length);
            return true;
        }
    }
    return false;
}

}  // namespace


namespace {

std::optional<Range> reference_part_range(const OpenDoc& doc, u32 ref_id, size_t tail_depth) {
    const auto& r = doc.model.refs[ref_id];
    if (!r.span || tail_depth >= r.parts_cnt) return std::nullopt;
    const auto sp = doc.model.spans[r.span];
    const auto& tokens = doc.lex.tokens;
    auto it = std::lower_bound(tokens.begin(), tokens.end(), sp.offset,
        [](const text::Token& t, u32 offset) { return t.offset < offset; });
    size_t skip = r.parts_cnt - tail_depth - 1;
    using K = text::TokKind;
    for (; it != tokens.end() && it->offset < sp.offset + sp.length; ++it) {
        if (it->kind != K::Ident && it->kind != K::QIdent && it->kind != K::Hash) continue;
        if (skip) { --skip; continue; }
        const auto start = it->offset;
        if (it->kind == K::Hash && (it + 1) != tokens.end() && (it + 1)->kind == K::Int) ++it;
        return Range{doc.line_index.position_of(start), doc.line_index.position_of(it->offset + it->length)};
    }
    return std::nullopt;
}

}  // namespace

std::vector<DefinitionLocation> DocumentSession::references_at(const std::string& uri,
                                                               Position pos,
                                                               bool include_declaration) const {
    std::vector<DefinitionLocation> out;
    auto def = definition_at(uri, pos);
    if (!def) return out;

    const std::string target_cpath = def->canonical_path;
    const std::string decl_uri = def->uri;

    // Candidate documents: the declaring doc, its transitive dependents, the
    // current doc, and every OPEN document — a document can reference the
    // target without appearing in the dependency index.
    std::unordered_set<std::string> candidate_uris;
    candidate_uris.insert(decl_uri);
    candidate_uris.insert(uri);
    for (const auto& dep : workspace_.transitive_dependents(decl_uri)) {
        candidate_uris.insert(dep);
    }
    for (const auto& [open_uri, _] : docs_) candidate_uris.insert(open_uri);

    refactor::RefactorWorkspace ws;
    for (const auto& cand_uri : candidate_uris) {
        const auto* doc = ensure_analyzed(cand_uri);
        if (!doc) continue;
        ws.add_document(cand_uri, doc->model);
    }

    auto add_unique = [&](const DefinitionLocation& loc) {
        for (const auto& ex : out) {
            if (ex.uri == loc.uri &&
                ex.range.start.line == loc.range.start.line &&
                ex.range.start.character == loc.range.start.character &&
                ex.range.end.line == loc.range.end.line &&
                ex.range.end.character == loc.range.end.character) {
                return;
            }
        }
        out.push_back(loc);
    };

    if (target_cpath.starts_with('!')) {
        if (include_declaration) add_unique(*def);
        for (const auto& candidate : candidate_uris) {
            const auto* source = ensure_analyzed(candidate);
            if (!source) continue;
            for (const auto& mount : source->model.mounts) {
                if (!mount.is_ref) continue;
                const auto name = source->model.format_ref(mount.path);
                if (candidate != decl_uri && !name.starts_with('/')) continue;
                if (metadata_path(source->model, name) != target_cpath) continue;
                add_unique({candidate, metadata_name_range(*source, mount.path), target_cpath});
            }
        }
        return out;
    }

    // 1. Declaration site.
    if (include_declaration) {
        const auto* decl_doc = ensure_analyzed(decl_uri);
        if (decl_doc) {
            if (const auto* decl_node = decl_doc->sema_res.graph.find_node(target_cpath)) {
                Range r = range_for_entry(*decl_doc, decl_node->entry_id);
                if (decl_node->entry_id < decl_doc->model.entries.size()) {
                    const auto& entry = decl_doc->model.entries[decl_node->entry_id];
                    const u32 sp_id = entry.head ? decl_doc->model.refs[entry.head].span : entry.span;
                    if (sp_id > 0 && sp_id < decl_doc->model.spans.size()) {
                        const Span& sp = decl_doc->model.spans[sp_id];
                        (void)find_ident_token_range(*decl_doc, sp.offset, sp.offset + sp.length,
                                                     decl_node->name, r);
                    }
                }
                add_unique({decl_uri, r, target_cpath});
            }
        }
    }

    for (const auto& ref : refactor::find_references(ws, decl_uri, target_cpath, true)) {
        const auto* doc = ensure_analyzed(ref.doc);
        if (!doc) continue;
        const auto suffix = std::string_view(ref.target_path).substr(target_cpath.size());
        size_t depth = 0;
        bool in_bt = false;
        for (char c : suffix) {
            if (c == '`') in_bt = !in_bt;
            else if (c == '/' && !in_bt) ++depth;
        }
        if (auto range = reference_part_range(*doc, ref.ref_id, depth)) add_unique({ref.doc, *range, target_cpath});
    }

    std::sort(out.begin(), out.end(),
              [](const DefinitionLocation& a, const DefinitionLocation& b) {
                  if (a.uri != b.uri) return a.uri < b.uri;
                  if (a.range.start.line != b.range.start.line) {
                      return a.range.start.line < b.range.start.line;
                  }
                  return a.range.start.character < b.range.start.character;
              });
    return out;
}


namespace {

/// Apply LSP text edits (sorted by position) to `source`, producing new text.
/// Returns an empty string when an edit range is out of bounds.
std::string apply_text_edits(const std::string& source, const LineIndex& index,
                             std::vector<TextEditItem> edits) {
    auto offset_of = [&](Position p) -> size_t {
        if (p.line >= index.line_count()) return std::string::npos;
        return index.offset_of(p);  // u32 offset
    };

    struct Applied { size_t start; size_t end; std::string text; };
    std::vector<Applied> applied;
    applied.reserve(edits.size());
    for (const auto& e : edits) {
        const size_t s = offset_of(e.range.start);
        const size_t t = offset_of(e.range.end);
        if (s == std::string::npos || t == std::string::npos || s > t || t > source.size()) {
            return std::string();
        }
        applied.push_back({s, t, e.new_text});
    }
    // Apply back-to-front so earlier offsets stay valid.
    std::sort(applied.begin(), applied.end(), [](const Applied& a, const Applied& b) {
        if (a.start != b.start) return a.start > b.start;
        return a.end > b.end;
    });

    std::string out = source;
    size_t prev_start = std::string::npos;
    for (const auto& a : applied) {
        if (a.end > prev_start || a.start > a.end || a.end > out.size()) continue;
        out.replace(a.start, a.end - a.start, a.text);
        prev_start = a.start;
    }
    return out;
}

}  // namespace



namespace {

/// Declared type name of an entry, or "" when it has none.
std::string declared_type_of_entry(const vsl::Model& m, u32 eid) {
    if (eid == vsl::kNullId || eid >= m.entries.size()) return {};
    const auto& e = m.entries[eid];
    if (e.tail == vsl::kNullId || e.tail >= m.tails.size()) return {};
    const auto& t = m.tails[e.tail];
    if (t.kind != vsl::TailKind::Typed) return {};
    if (t.a == vsl::kNullId || t.a >= m.types.size()) return {};
    if (m.types[t.a].kind != vsl::TypeKind::Named) return {};
    return m.format_ref(m.types[t.a].a);
}

}  // namespace


namespace {

/// Text of a value as it would appear in source, or "" when it has no scalar
/// rendering (a container, for instance).
std::string value_text(const vsl::Model& m, u32 vid) {
    if (vid == vsl::kNullId || vid >= m.values.size()) return {};
    const auto& v = m.values[vid];
    switch (v.kind) {
        case vsl::ValueKind::Int: return std::to_string(static_cast<vsl::i64>(v.payload));
        case vsl::ValueKind::Float: return std::to_string(std::bit_cast<double>(v.payload));
        case vsl::ValueKind::String: return "\"" + std::string(m.str(static_cast<u32>(v.payload))) + "\"";
        case vsl::ValueKind::Ref: return std::string(m.format_ref(static_cast<u32>(v.payload)));
        case vsl::ValueKind::Eval: return "${" + std::string(m.format_ref(static_cast<u32>(v.payload))) + "}";
        default: return {};
    }
}

/// Value carried by an entry's tail, or kNullId.
u32 tail_value_of_entry(const vsl::Model& m, u32 eid) {
    if (eid == vsl::kNullId || eid >= m.entries.size()) return vsl::kNullId;
    u32 t = m.entries[eid].tail;
    for (int d = 0; d < 8 && t != vsl::kNullId && t < m.tails.size(); ++d) {
        const auto& tr = m.tails[t];
        if (tr.kind == vsl::TailKind::Typed) { t = tr.b; continue; }
        if (tr.kind == vsl::TailKind::Bind || tr.kind == vsl::TailKind::Bare ||
            tr.kind == vsl::TailKind::In) {
            return (tr.a != vsl::kNullId && tr.a < m.values.size()) ? tr.a : vsl::kNullId;
        }
        return vsl::kNullId;
    }
    return vsl::kNullId;
}

}  // namespace


bool DocumentSession::collect_value_edits(const OpenDoc& doc, const vsl::Model& after,
                                          std::vector<TextEditItem>& out,
                                          std::string& err) const {
    for (const auto& w : sema::walk_entries(doc.model)) {
        if (w.entry_id >= doc.model.entries.size()) continue;
        const u32 old_vid = tail_value_of_entry(doc.model, w.entry_id);
        if (old_vid == kNullId) continue;
        const u32 new_vid = tail_value_of_entry(after, w.entry_id);
        const std::string old_text = value_text(doc.model, old_vid);
        const std::string new_text = value_text(after, new_vid);
        if (old_text.empty() || old_text == new_text) continue;

        const auto sid = doc.model.values[old_vid].span;
        if (!sid || sid >= doc.model.spans.size()) {
            err = "could not locate the value for `" + old_text + "` in " + w.canonical_path;
            return false;
        }
        const auto sp = doc.model.spans[sid];
        const Range r{doc.line_index.position_of(sp.offset), doc.line_index.position_of(sp.offset + sp.length)};
        out.push_back(TextEditItem{r, new_text});
    }
    return true;
}



std::optional<WorkspaceEdit> DocumentSession::move_at(const std::string& uri,
                                                      const std::string& target_path,
                                                      const std::string& new_parent_path) {
    last_move_error_.clear();
    const OpenDoc* doc = ensure_analyzed(uri);
    if (!doc) {
        last_move_error_ = "document could not be analysed";
        return std::nullopt;
    }

    refactor::RefactorRequest req;
    req.kind = "move";
    req.model = doc->model;
    req.target_path = target_path;
    req.new_parent_path = new_parent_path;

    static const refactor::RefactorRegistry registry = refactor::builtin_registry();
    const refactor::RefactorEngine engine(&registry);
    const refactor::RefactorPlan plan = engine.plan(req);
    if (!plan.ok) {
        last_move_error_ = plan.error;
        return std::nullopt;
    }

    vsl::Model after;
    try {
        after = vsl::apply_patch(doc->model, plan.patch);
    } catch (const std::exception& ex) {
        last_move_error_ = std::string("could not compute the moved model: ") + ex.what();
        return std::nullopt;
    }

    // Source statement span.
    u32 src_off = 0, src_len = 0;
    bool found_src = false;
    for (const auto& w : sema::walk_entries(doc->model)) {
        if (w.canonical_path != target_path) continue;
        if (w.entry_id >= doc->model.entries.size()) break;
        const u32 sid = doc->model.entries[w.entry_id].span;
        if (sid == 0 || sid >= doc->model.spans.size()) break;
        src_off = doc->model.spans[sid].offset;
        src_len = doc->model.spans[sid].length;
        found_src = true;
        break;
    }
    if (!found_src || src_off > doc->source.size() || src_len > doc->source.size() - src_off) {
        last_move_error_ = "target entry has no valid source span";
        return std::nullopt;
    }
    const std::string stmt(doc->source, src_off, src_len);

    // Destination container's closing brace.
    u32 dst_open_line_start = 0;
    bool have_dst = false;
    u32 dst_indent_len = 0;
    u32 dst_close_off = static_cast<u32>(doc->source.size());
    if (!new_parent_path.empty()) {
        for (const auto& w : sema::walk_entries(doc->model)) {
            if (w.canonical_path != new_parent_path) continue;
            if (w.entry_id >= doc->model.entries.size()) break;
            const u32 sid = doc->model.entries[w.entry_id].span;
            if (sid == 0 || sid >= doc->model.spans.size()) break;
            const Span& sp = doc->model.spans[sid];
            // The block's span ends with its closing brace.
            if (sp.length == 0 || sp.offset > doc->source.size() ||
                sp.length > doc->source.size() - sp.offset ||
                doc->source[sp.offset + sp.length - 1] != '}') break;
            dst_close_off = sp.offset + sp.length - 1;
            const Position dp = doc->line_index.position_of(sp.offset);
            dst_open_line_start = sp.offset - dp.character;
            dst_indent_len = dp.character;
            have_dst = true;
            break;
        }
    } else {
        have_dst = true;  // moving to the document root: append at the end
    }
    if (!have_dst) {
        last_move_error_ = "destination parent has no block to insert into: " + new_parent_path;
        return std::nullopt;
    }

    WorkspaceEdit edit;
    auto& edits = edit.changes[uri];

    // 1. Delete the statement from its current position.
    u32 del_end = src_off + src_len;
    if (del_end < doc->source.size() && doc->source[del_end] == '\n') ++del_end;
    edits.push_back(TextEditItem{
        Range{doc->line_index.position_of(src_off), doc->line_index.position_of(del_end)}, ""});

    // 2. Insert it inside the destination, indented one level past the block.
    const std::string inner_indent(dst_indent_len + 2, ' ');
    const u32 insert_at = dst_close_off;
    edits.push_back(TextEditItem{
        Range{doc->line_index.position_of(insert_at), doc->line_index.position_of(insert_at)},
        (insert_at > 0 && doc->source[insert_at - 1] == '\n' ? "" : "\n") + inner_indent +
            stmt + "\n" + std::string(dst_indent_len, ' ')});

    // 3. Rewrite the values whose path changed.
    {
        std::string verr;
        if (!collect_value_edits(*doc, after, edits, verr)) {
            last_move_error_ = verr;
            return std::nullopt;
        }
    }

    // 4. Verify against the structural plan.
    const std::string rewritten = apply_text_edits(doc->source, doc->line_index, edits);
    if (rewritten.empty()) {
        last_move_error_ = "the move edits did not apply";
        return std::nullopt;
    }
    auto reparsed = text::parse_text(rewritten);
    if (reparsed.diags.has_errors()) {
        last_move_error_ = "the edited document does not parse: " +
                           (reparsed.diags.items.empty() ? std::string()
                                                         : reparsed.diags.items.front().message);
        return std::nullopt;
    }
    if (hash_model(reparsed.model) != plan.after_hash) {
        last_move_error_ = "the edits diverge from the structural plan";
        return std::nullopt;
    }
    (void)dst_open_line_start;
    return edit;
}

std::optional<WorkspaceEdit> DocumentSession::extract_at(const std::string& uri,
                                                         const std::string& target_path,
                                                         std::string_view wrapper_name) {
    last_extract_error_.clear();
    const OpenDoc* doc = ensure_analyzed(uri);
    if (!doc) {
        last_extract_error_ = "document could not be analysed";
        return std::nullopt;
    }

    refactor::RefactorRequest req;
    req.kind = "extract";
    req.model = doc->model;
    req.target_path = target_path;
    req.new_name = std::string(wrapper_name);

    static const refactor::RefactorRegistry registry = refactor::builtin_registry();
    const refactor::RefactorEngine engine(&registry);
    const refactor::RefactorPlan plan = engine.plan(req);
    if (!plan.ok) {
        last_extract_error_ = plan.error;
        return std::nullopt;
    }

    vsl::Model after;
    try {
        after = vsl::apply_patch(doc->model, plan.patch);
    } catch (const std::exception& ex) {
        last_extract_error_ = std::string("could not compute the extracted model: ") + ex.what();
        return std::nullopt;
    }

    // Locate the target statement's span.
    u32 span_off = 0, span_len = 0;
    bool found = false;
    for (const auto& w : sema::walk_entries(doc->model)) {
        if (w.canonical_path != target_path) continue;
        if (w.entry_id >= doc->model.entries.size()) break;
        const u32 sid = doc->model.entries[w.entry_id].span;
        if (sid == 0 || sid >= doc->model.spans.size()) break;
        span_off = doc->model.spans[sid].offset;
        span_len = doc->model.spans[sid].length;
        found = true;
        break;
    }
    if (!found) {
        last_extract_error_ = "target entry has no source span";
        return std::nullopt;
    }

    // Leading whitespace of the target's line, reused for the closing brace.
    const Position p = doc->line_index.position_of(span_off);
    const u32 line_start = span_off - p.character;
    const std::string indent(doc->source, line_start, p.character);

    WorkspaceEdit edit;
    auto& edits = edit.changes[uri];

    // 1. Open the wrapper on its own line, before the statement's line.
    edits.push_back(TextEditItem{
        Range{doc->line_index.position_of(line_start), doc->line_index.position_of(line_start)},
        std::string(wrapper_name) + " => {\n"});
    // 2. Close it after the statement, at the same indentation.
    const u32 end_off = span_off + span_len;
    edits.push_back(TextEditItem{
        Range{doc->line_index.position_of(end_off), doc->line_index.position_of(end_off)},
        "\n" + indent + "}"});

    // 3. Rewrite the values that gained a path level.
    {
        std::string verr;
        if (!collect_value_edits(*doc, after, edits, verr)) {
            last_extract_error_ = verr;
            return std::nullopt;
        }
    }

    // 4. Verify: the edits must reproduce the planned model exactly.
    const std::string rewritten = apply_text_edits(doc->source, doc->line_index, edits);
    if (rewritten.empty()) {
        last_extract_error_ = "the extract edits did not apply";
        return std::nullopt;
    }
    auto reparsed = text::parse_text(rewritten);
    if (reparsed.diags.has_errors()) {
        last_extract_error_ = "the edited document does not parse: " +
                              (reparsed.diags.items.empty() ? std::string()
                                                            : reparsed.diags.items.front().message);
        return std::nullopt;
    }
    if (hash_model(reparsed.model) != plan.after_hash) {
        last_extract_error_ = "the edits diverge from the structural plan";
        return std::nullopt;
    }
    return edit;
}

std::optional<WorkspaceEdit> DocumentSession::inline_at(const std::string& uri,
                                                        const std::string& target_path) {
    last_inline_error_.clear();
    const OpenDoc* doc = ensure_analyzed(uri);
    if (!doc) {
        last_inline_error_ = "document could not be analysed";
        return std::nullopt;
    }

    refactor::RefactorRequest req;
    req.kind = "inline";
    req.model = doc->model;
    req.target_path = target_path;

    static const refactor::RefactorRegistry registry = refactor::builtin_registry();
    const refactor::RefactorEngine engine(&registry);
    const refactor::RefactorPlan plan = engine.plan(req);
    if (!plan.ok) {
        last_inline_error_ = plan.error;
        return std::nullopt;
    }

    vsl::Model after;
    try {
        after = vsl::apply_patch(doc->model, plan.patch);
    } catch (const std::exception& ex) {
        last_inline_error_ = std::string("could not compute the inlined model: ") + ex.what();
        return std::nullopt;
    }

    WorkspaceEdit edit;
    auto& edits = edit.changes[uri];

    // 1. Delete the inlined statement (its span, plus the trailing newline).
    u32 target_span_off = 0, target_span_len = 0;
    bool found_target = false;
    for (const auto& w : sema::walk_entries(doc->model)) {
        if (w.canonical_path != target_path) continue;
        if (w.entry_id >= doc->model.entries.size()) break;
        const u32 sid = doc->model.entries[w.entry_id].span;
        if (sid == 0 || sid >= doc->model.spans.size()) break;
        target_span_off = doc->model.spans[sid].offset;
        target_span_len = doc->model.spans[sid].length;
        found_target = true;
        break;
    }
    if (!found_target) {
        last_inline_error_ = "target entry has no source span";
        return std::nullopt;
    }
    u32 del_end = target_span_off + target_span_len;
    if (del_end < doc->source.size() && doc->source[del_end] == '\n') ++del_end;
    edits.push_back(TextEditItem{
        Range{doc->line_index.position_of(target_span_off),
              doc->line_index.position_of(del_end)},
        ""});

    // 2. Replace the VALUE at each site where it changed. Comparing reference
    //    TEXT is not enough (see collect_value_edits).
    {
        std::string verr;
        if (!collect_value_edits(*doc, after, edits, verr)) {
            last_inline_error_ = verr;
            return std::nullopt;
        }
    }

    // 3. Verify: the edits must reproduce the planned model exactly.
    const std::string rewritten = apply_text_edits(doc->source, doc->line_index, edits);
    if (rewritten.empty()) {
        last_inline_error_ = "the inline edits did not apply";
        return std::nullopt;
    }
    auto reparsed = text::parse_text(rewritten);
    if (reparsed.diags.has_errors()) {
        last_inline_error_ = "the edited document does not parse";
        return std::nullopt;
    }
    if (hash_model(reparsed.model) != plan.after_hash) {
        last_inline_error_ = "the edits diverge from the structural plan";
        return std::nullopt;
    }
    return edit;
}

std::optional<WorkspaceEdit> DocumentSession::change_type_at(const std::string& uri,
                                                             const std::string& target_path,
                                                             std::string_view new_type) {
    last_change_type_error_.clear();
    if (new_type.empty()) {
        last_change_type_error_ = "new type is empty";
        return std::nullopt;
    }
    const OpenDoc* doc = ensure_analyzed(uri);
    if (!doc) {
        last_change_type_error_ = "document could not be analysed";
        return std::nullopt;
    }

    const auto* node = doc->sema_res.graph.find_node(target_path);
    if (!node) {
        last_change_type_error_ = "path not found in this document: " + target_path;
        return std::nullopt;
    }
    if (node->entry_id >= doc->model.entries.size()) {
        last_change_type_error_ = "entry id out of range";
        return std::nullopt;
    }
    const std::string old_type = declared_type_of_entry(doc->model, node->entry_id);
    if (old_type.empty()) {
        last_change_type_error_ = "entry has no declared type: " + target_path;
        return std::nullopt;
    }

    // Locate the type-name token inside the entry's own span, so only that
    // token is replaced and the rest of the document keeps its formatting.
    const u32 span_id = doc->model.entries[node->entry_id].span;
    if (span_id == 0 || span_id >= doc->model.spans.size()) {
        last_change_type_error_ = "entry has no source span";
        return std::nullopt;
    }
    const Span& sp = doc->model.spans[span_id];
    Range type_range;
    if (!find_ident_token_range(*doc, sp.offset, sp.offset + sp.length, old_type, type_range)) {
        last_change_type_error_ = "could not locate the type token for `" + old_type + "`";
        return std::nullopt;
    }

    WorkspaceEdit edit;
    edit.changes[uri].push_back(TextEditItem{type_range, std::string(new_type)});

    // Verify against the structural refactor, the same discipline rename uses:
    // if the text edit does not reproduce the planned model, refuse.
    refactor::RefactorRequest req;
    req.kind = "change-type";
    req.model = doc->model;
    req.profile = &profile_;
    req.target_path = target_path;
    req.new_type = std::string(new_type);

    static const refactor::RefactorRegistry registry = refactor::builtin_registry();
    const refactor::RefactorEngine engine(&registry);
    const refactor::RefactorPlan plan = engine.plan(req);
    if (!plan.ok) {
        last_change_type_error_ = plan.error;
        return std::nullopt;
    }

    const std::string rewritten =
        apply_text_edits(doc->source, doc->line_index, edit.changes[uri]);
    if (rewritten.empty()) {
        last_change_type_error_ = "the type edit did not apply";
        return std::nullopt;
    }
    auto reparsed = text::parse_text(rewritten);
    if (reparsed.diags.has_errors()) {
        last_change_type_error_ = "the edited document does not parse";
        return std::nullopt;
    }
    if (hash_model(reparsed.model) != plan.after_hash) {
        last_change_type_error_ = "the type edit diverges from the structural plan";
        return std::nullopt;
    }
    return edit;
}

void DocumentSession::record_refactor(const std::string& kind, const WorkspaceEdit& edit) {
    UndoEntry entry;
    entry.kind = kind;
    for (const auto& [uri, edits] : edit.changes) {
        const auto* doc = find_document(uri);
        if (!doc) continue;
        const std::string after = apply_text_edits(doc->source, doc->line_index, edits);
        if (after.empty()) continue;  // edits did not apply cleanly; do not record
        entry.docs.push_back({uri, {doc->source, after}});
    }
    if (!entry.docs.empty()) undo_stack_.push_back(std::move(entry));
}

std::optional<WorkspaceEdit> DocumentSession::undo_refactor() {
    last_undo_error_.clear();
    if (undo_stack_.empty()) {
        last_undo_error_ = "nothing to undo";
        return std::nullopt;
    }
    const UndoEntry entry = undo_stack_.back();

    // Refuse rather than clobber: if a document moved on since the refactor,
    // restoring its recorded text would discard the user's later edits.
    for (const auto& [uri, texts] : entry.docs) {
        const auto* doc = find_document(uri);
        if (!doc) {
            last_undo_error_ = "document is no longer open: " + uri;
            return std::nullopt;
        }
        if (doc->source != texts.second) {
            last_undo_error_ = "document changed since the refactor: " + uri;
            return std::nullopt;
        }
    }

    WorkspaceEdit edit;
    for (const auto& [uri, texts] : entry.docs) {
        const auto* doc = find_document(uri);
        if (!doc) continue;
        // Replace the whole document: the recorded text is authoritative, and a
        // whole-document range needs no per-edit position arithmetic against a
        // document we have already verified matches.
        TextEditItem te;
        te.range.start = Position{0, 0};
        te.range.end = doc->line_index.position_of(static_cast<u32>(doc->source.size()));
        te.new_text = texts.first;
        edit.changes[uri].push_back(std::move(te));
    }

    undo_stack_.pop_back();
    return edit;
}

std::optional<WorkspaceEdit> DocumentSession::rename_at(const std::string& uri,
                                                        Position pos,
                                                        std::string_view new_name) const {
    last_rename_error_.clear();

    if (new_name.empty()) {
        last_rename_error_ = "new name is empty";
        return std::nullopt;
    }

    // --- 1. Resolve what the cursor points at -------------------------------
    auto def = definition_at(uri, pos);
    if (!def) {
        last_rename_error_ = "no symbol at the given position";
        return std::nullopt;
    }

    // --- 2. Build a refactor workspace over every document that could refer to
    //        the target, and plan with the SAME engine `vsl rename --workspace`
    //        uses. This is what makes an editor rename and a CLI rename agree.
    // Same candidate set as references_at: without every open document, a
    // package named by a `using` can be absent, and WorkspaceResolver would skip
    // it and fall through to the next import — resolving a same-named entry in a
    // different package. The guard in the refactor would then refuse a rename
    // that is perfectly well-defined.
    std::unordered_set<std::string> candidate_uris;
    candidate_uris.insert(def->uri);
    candidate_uris.insert(uri);
    for (const auto& dep : workspace_.transitive_dependents(def->uri)) {
        candidate_uris.insert(dep);
    }
    for (const auto& [open_uri, _] : docs_) candidate_uris.insert(open_uri);

    refactor::RefactorWorkspace ws;
    for (const auto& cand : candidate_uris) {
        const auto* doc = ensure_analyzed(cand);
        if (!doc) continue;
        ws.add_document(cand, doc->model);
    }
    if (!ws.find_document(def->uri)) {
        last_rename_error_ = "declaring document could not be analysed";
        return std::nullopt;
    }

    refactor::RefactorRequest req;
    req.kind = "rename.workspace";
    req.workspace = &ws;
    req.target_path = def->canonical_path;
    req.new_name = std::string(new_name);

    static const refactor::RefactorRegistry registry = refactor::builtin_registry();
    const refactor::RefactorEngine engine(&registry);
    const refactor::RefactorPlan plan = engine.plan(req);
    if (!plan.ok) {
        last_rename_error_ = plan.error;
        return std::nullopt;
    }

    auto refs = references_at(uri, pos, /*include_declaration=*/true);
    if (refs.empty()) {
        last_rename_error_ = "no references found";
        return std::nullopt;
    }

    WorkspaceEdit edit;
    for (const auto& loc : refs) {
        edit.changes[loc.uri].push_back(TextEditItem{loc.range, std::string(new_name)});
    }

    // Verify both sets: a missing edit and an unplanned edit are equally unsafe.
    std::vector<std::string> to_verify;
    for (const auto& dp : plan.documents) to_verify.push_back(dp.doc);
    for (const auto& [uri_with_edits, _] : edit.changes) {
        if (std::find(to_verify.begin(), to_verify.end(), uri_with_edits) == to_verify.end()) {
            to_verify.push_back(uri_with_edits);
        }
    }

    for (const auto& doc_uri : to_verify) {
        const auto* doc = ensure_analyzed(doc_uri);
        if (!doc) {
            last_rename_error_ = "cannot analyse " + doc_uri + " to verify the rename";
            return std::nullopt;
        }
        std::vector<TextEditItem> edits;
        if (auto it = edit.changes.find(doc_uri); it != edit.changes.end()) edits = it->second;

        // Expected post-state: the plan's model when it has one, otherwise the
        // document must be UNCHANGED (an edit with no plan entry is an over-match).
        u64 expected_hash = 0;
        bool have_expected = false;
        for (const auto& dp : plan.documents) {
            if (dp.doc == doc_uri) {
                expected_hash = dp.after_hash;
                have_expected = true;
                break;
            }
        }
        if (!have_expected) {
            if (!edits.empty()) {
                last_rename_error_ =
                    "text edits diverge from the structural plan in " + doc_uri +
                    " (the plan changes nothing there, but an edit was produced)";
                return std::nullopt;
            }
            continue;
        }

        const std::string rewritten = apply_text_edits(doc->source, doc->line_index, edits);
        if (rewritten.empty()) {
            last_rename_error_ = "failed to apply edits to " + doc_uri;
            return std::nullopt;
        }
        auto reparsed = text::parse_text(rewritten);
        if (reparsed.diags.has_errors()) {
            last_rename_error_ = "renamed " + doc_uri + " does not parse";
            return std::nullopt;
        }
        if (hash_model(reparsed.model) != expected_hash) {
            last_rename_error_ = "text edits diverge from the structural plan in " + doc_uri;
            return std::nullopt;
        }
    }

    return edit;
}

}  // namespace vsl::lsp
