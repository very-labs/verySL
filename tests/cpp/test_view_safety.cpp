// A VSLB file is often mmap'd straight from disk, so a corrupt count or offset must not
// produce a read past the mapping. These cases corrupt the internal counts and then call
// the view accessors through a real mapping, where an out-of-range read faults instead of
// silently returning heap garbage.
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const std::string& what) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", what.c_str());
    }
}

vsl::u32 rd32(const std::vector<vsl::u8>& b, size_t o) {
    vsl::u32 v = 0;
    std::memcpy(&v, b.data() + o, 4);
    return v;
}

void wr32(std::vector<vsl::u8>& b, size_t o, vsl::u32 v) { std::memcpy(b.data() + o, &v, 4); }

/// Encode a small model and return the buffer plus the offset of each section header.
struct Encoded {
    std::vector<vsl::u8> bytes;
    size_t entr = 0, strt = 0, root = 0, hash = 0;
};

Encoded make_encoded() {
    Encoded out;
    auto r = vsl::text::parse_text("package /p\nS { A : int32 = 1 }\n");
    vsl::wire::EncodeOptions opts;
    opts.include_hashes = true;
    out.bytes = vsl::wire::encode(r.model, opts);
    const auto& b = out.bytes;
    const vsl::u16 nsec = static_cast<vsl::u16>(b[12] | (b[13] << 8));
    for (vsl::u16 i = 0; i < nsec; ++i) {
        const size_t p = 32 + static_cast<size_t>(i) * 16;
        const char* tag = reinterpret_cast<const char*>(b.data() + p);
        if (!std::strncmp(tag, "ENTR", 4)) out.entr = p;
        else if (!std::strncmp(tag, "STRT", 4)) out.strt = p;
        else if (!std::strncmp(tag, "ROOT", 4)) out.root = p;
        else if (!std::strncmp(tag, "HASH", 4)) out.hash = p;
    }
    return out;
}

/// Pad to a page multiple and write it, so the mapping ends exactly at the data.
std::filesystem::path write_mapped(std::vector<vsl::u8> bytes, const char* name) {
    while (bytes.size() % 4096 != 0) bytes.push_back(0);
    const auto path = std::filesystem::temp_directory_path() / name;
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    return path;
}

// Every count set far beyond the section length must degrade to "absent".
void test_inflated_counts_are_safe() {
    Encoded e = make_encoded();
    check(e.entr != 0 && e.strt != 0 && e.root != 0, "sections located");
    if (e.entr) wr32(e.bytes, rd32(e.bytes, e.entr + 8), 0xFFFFFFFFu);   // entry count
    if (e.strt) wr32(e.bytes, rd32(e.bytes, e.strt + 8), 0xFFFFFFFFu);   // string count
    if (e.hash) wr32(e.bytes, rd32(e.bytes, e.hash + 8) + 4, 0xFFFFFFFFu);
    if (e.root) {
        wr32(e.bytes, rd32(e.bytes, e.root + 8) + 16, 0xFFFFFFFFu);      // root count
        wr32(e.bytes, rd32(e.bytes, e.root + 8) + 12, 0x000F4240u);      // root offset
    }

    const auto path = write_mapped(e.bytes, "vsl_view_safety_counts.vslb");
    auto f = vsl::wire::MmapFile::open(path.string());
    check(f.valid(), "mapping opened");
    if (!f.valid()) return;

    auto v = vsl::wire::VslbView::open(f.bytes());
    check(v.string_at(999999).empty(), "string_at past the table returns empty");
    check(v.root_entry_id(0) == vsl::kNullId, "root_entry_id past CHLD returns null");
    check(v.entry_head_ref(999999) == vsl::kNullId, "entry_head_ref past ENTR returns null");
    check(v.entry_hash_at(999999) == 0, "entry_hash_at past HASH returns zero");
    check(v.string_at(0).empty() || v.string_at(0).size() < 4096,
          "a surviving string slice stays inside the mapping");
}

// A truncated buffer must be rejected at open, not read later.
void test_truncated_is_rejected() {
    Encoded e = make_encoded();
    e.bytes.resize(e.bytes.size() / 2);
    bool threw = false;
    try {
        (void)vsl::wire::VslbView::open(e.bytes);
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, "a truncated buffer is refused at open");
}

// Hostile wire::decode() buffers with inflated counts / missing sections must throw, not crash.
void test_decode_rejects_hostile_buffers() {
    Encoded e = make_encoded();
    if (e.strt) wr32(e.bytes, rd32(e.bytes, e.strt + 8) + 0, 0x000F4240u);
    bool threw = false;
    try {
        (void)vsl::wire::decode(e.bytes);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw, "decode() rejects inflated STRT count with runtime_error");

    // Crafted DLT3 buffer with RunBool run = UINT64_MAX (10-byte uleb128).
    std::vector<vsl::u8> dlt3 = {'D', 'L', 'T', '3', 0x00,  // magic + flags=0
                                 0x01,                       // count = 1
                                 0x00,                       // sdelta = 0
                                 11,                         // Dlt3ValTag::RunBool
                                 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01};
    threw = false;
    try {
        (void)vsl::wire::decode_value_delta(dlt3);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw, "decode_value_delta() rejects RunBool u64 overflow");

    // Deeply nested text input must emit E0199 instead of overflowing the stack.
    std::string deep = "package /p\nA ";
    for (int i = 0; i < 1500; ++i) deep += "{ X ";
    deep += "= 1";
    for (int i = 0; i < 1500; ++i) deep += " }";
    auto pr = vsl::text::parse_text(deep);
    check(pr.diags.has_errors() && pr.diags.items.front().code == "E0199",
          "parser rejects deeply nested input with E0199");
    std::string generic = "package /p\nA : ";
    for (int i = 0; i < 1500; ++i) generic += "List<";
    generic += "int32" + std::string(1500, '>');
    auto types = vsl::text::parse_text(generic);
    check(types.diags.has_errors() && types.diags.items.front().code == "E0199",
          "parser rejects deeply nested generic types with E0199");
    auto seq = vsl::text::parse_text("package /p\nA : " + std::string(1500, '[') + "int32" + std::string(1500, ']'));
    check(seq.diags.has_errors() && seq.diags.items.front().code == "E0199",
          "parser rejects deeply nested sequences with E0199");

    // INT64_MIN decimal literal must not silently corrupt to INT64_MIN + 1.
    auto min_pr = vsl::text::parse_text("package /p\nM : int64 = -9223372036854775808\n");
    check(!min_pr.diags.has_errors(), "INT64_MIN parses without error");
    bool got_min = false;
    for (const auto& v : min_pr.model.values) {
        if (v.kind == vsl::ValueKind::Int && static_cast<vsl::i64>(v.payload) == INT64_MIN) {
            got_min = true;
        }
    }
    check(got_min, "INT64_MIN value is preserved exactly");
}

void test_decode_budget() {
    const auto bytes = make_encoded().bytes;
    const auto model = vsl::wire::decode(bytes);
    const auto count = vsl::validate(model).visited;
    check(vsl::wire::DecodeOptions{}.max_nodes == vsl::ValidateLimits{}.max_nodes,
          "decode keeps the default validation budget");
    check(vsl::wire::decode(bytes, {.max_nodes = count}).structural_equals(model),
          "decode accepts a model at its exact budget");
    bool rejected = false;
    try { (void)vsl::wire::decode(bytes, {.max_nodes = count - 1}); }
    catch (const std::runtime_error& e) { rejected = std::string(e.what()).ends_with("node budget exceeded"); }
    check(rejected, "decode rejects a model one node over budget");
}

void test_data_ref_validation() {
    auto parsed = vsl::text::parse_text("A = @outer(child = @inner)#sha256:abcd\nB = []\n");
    const auto bytes = vsl::wire::encode(parsed.model);
    const auto view = vsl::wire::VslbView::open_verified(bytes);
    const auto id = view.entry_value_id(view.root_entry_id(0));
    size_t values = 0, children = 0;
    for (size_t i = 0; i < rd32(bytes, 12); ++i) {
        const size_t p = 32 + i * 16;
        if (!std::memcmp(bytes.data() + p, "VALU", 4)) values = rd32(bytes, p + 8);
        if (!std::memcmp(bytes.data() + p, "CHLD", 4)) children = rd32(bytes, p + 8);
    }
    const auto value = values + 4 + (id - 1) * 16;
    const auto record = children + 4 + rd32(bytes, value + 4) * 4;
    auto reject = [&](size_t at, vsl::u32 word) {
        auto bad = bytes;
        wr32(bad, at, word);
        check(!vsl::wire::VslbView::open(bad).verify(), "view rejects invalid data reference");
        bool threw = false;
        try { (void)vsl::wire::decode(bad); } catch (const std::runtime_error&) { threw = true; }
        check(threw, "model rejects invalid data reference");
    };
    reject(value + 8, 0);
    reject(value + 4, UINT32_MAX);
    for (size_t i = 0; i < 4; ++i) reject(record + i * 4, UINT32_MAX);
    reject(record + 4, view.tail_body_container(view.entry_tail(view.root_entry_id(1))));
    auto model = vsl::wire::decode(bytes);
    model.data_refs[2].params = model.data_refs[1].params;
    check(!vsl::validate(model).ok, "model rejects cycles through data reference parameters");
}

void test_view_verify_and_cycle_rejection() {
    Encoded e = make_encoded();
    auto v = vsl::wire::VslbView::open_verified(e.bytes);
    check(v.verified(), "open_verified marks valid VSLB as verified");
    int visited = 0;
    bool walked = v.for_each_entry_preorder_verified([&](vsl::u32 eid, vsl::u32) {
        ++visited;
        return eid != vsl::kNullId;
    });
    check(walked && visited == 2, "verified preorder walk visits S and A");

    // Corrupting ENTR count must fail verify().
    Encoded bad = make_encoded();
    if (bad.entr) wr32(bad.bytes, rd32(bad.bytes, bad.entr + 8), 0x000F4240u);
    auto bv = vsl::wire::VslbView::open(bad.bytes);
    std::string err;
    check(!bv.verify(&err) && !err.empty(), "verify() rejects inflated ENTR count");
    check(!bv.verified(), "failed verify() leaves verified() false");
    check(!bv.for_each_entry_preorder_verified([](vsl::u32, vsl::u32) { return true; }),
          "for_each_entry_preorder_verified refuses unverified view");

    // Corrupting CONT child entry to point back to parent S creates a cycle; verify() must reject it.
    Encoded cyc = make_encoded();
    const auto& b = cyc.bytes;
    size_t chld_hdr = 0, cont_hdr = 0;
    const vsl::u16 nsec = static_cast<vsl::u16>(b[12] | (b[13] << 8));
    for (vsl::u16 i = 0; i < nsec; ++i) {
        const size_t p = 32 + static_cast<size_t>(i) * 16;
        const char* tag = reinterpret_cast<const char*>(b.data() + p);
        if (!std::strncmp(tag, "CHLD", 4)) chld_hdr = p;
        else if (!std::strncmp(tag, "CONT", 4)) cont_hdr = p;
    }
    check(chld_hdr != 0 && cont_hdr != 0, "CHLD and CONT sections located");
    if (chld_hdr && cont_hdr) {
        const vsl::u32 chld_off = rd32(cyc.bytes, chld_hdr + 8);
        const vsl::u32 cont_off = rd32(cyc.bytes, cont_hdr + 8);
        const vsl::u32 cont_entries_off = rd32(cyc.bytes, cont_off + 4 + 4);
        const vsl::u32 root_eid = v.root_entry_id(0);
        wr32(cyc.bytes, chld_off + 4 + static_cast<size_t>(cont_entries_off) * 4, root_eid);
        auto cv = vsl::wire::VslbView::open(cyc.bytes);
        std::string cerr;
        check(!cv.verify(&cerr) && cerr.find("cycle") != std::string::npos,
              "verify() rejects cyclic container hierarchy");
    }

    // Duplicate child entry (diamond DAG) must also be rejected by verify() to prevent
    // exponential blowup in preorder traversal.
    auto r2 = vsl::text::parse_text("package /p\nS { A : int32 = 1\n B : int32 = 2 }\n");
    auto b2 = vsl::wire::encode(r2.model, true);
    size_t chld2 = 0, cont2 = 0;
    const vsl::u16 nsec2 = static_cast<vsl::u16>(b2[12] | (b2[13] << 8));
    for (vsl::u16 i = 0; i < nsec2; ++i) {
        const size_t p = 32 + static_cast<size_t>(i) * 16;
        const char* tag = reinterpret_cast<const char*>(b2.data() + p);
        if (!std::strncmp(tag, "CHLD", 4)) chld2 = p;
        else if (!std::strncmp(tag, "CONT", 4)) cont2 = p;
    }
    if (chld2 && cont2) {
        const vsl::u32 chld_off = rd32(b2, chld2 + 8);
        const vsl::u32 cont_off = rd32(b2, cont2 + 8);
        const vsl::u32 eoff = rd32(b2, cont_off + 4 + 4);
        const vsl::u32 first_child = rd32(b2, chld_off + 4 + static_cast<size_t>(eoff) * 4);
        wr32(b2, chld_off + 4 + static_cast<size_t>(eoff + 1) * 4, first_child);
        auto dv = vsl::wire::VslbView::open(b2);
        std::string derr;
        check(!dv.verify(&derr) && derr.find("DAG") != std::string::npos,
              "verify() rejects shared-node diamond DAG");
    }

    // Zero-copy mount lookup on VslbView + canonical Model::find_mount_string_field
    auto rm = vsl::text::parse_text("package /m\n#[Tag{ role = \"hero\" }]\nA: Entity = 1\n");
    check(!rm.diags.has_errors(), "mount test parses");
    const vsl::u32 aeid = rm.model.root_entries.empty() ? 0 : rm.model.root_entries[0];
    auto role = rm.model.find_mount_string_field(aeid, "Tag", "role");
    check(role.has_value() && *role == "hero", "Model::find_mount_string_field resolves Tag.role");
    auto mb = vsl::wire::encode(rm.model, true);
    auto mv = vsl::wire::VslbView::open_verified(mb);
    check(mv.entry_has_mount(mv.root_entry_id(0), "Tag") &&
              !mv.entry_has_mount(mv.root_entry_id(0), "Other"),
          "VslbView::entry_has_mount works zero-copy");

    auto names = vsl::text::parse_text("package /n\nA = .Name\nB = .wrong.Name\nC = .`wrong.Name`\nD = Name\nE = .#0\nF = .Name.#0\n");
    check(!names.diags.has_errors(), "scoped names parse");
    auto nb = vsl::wire::encode(names.model, true);
    auto nv = vsl::wire::VslbView::open_verified(nb);
    auto ref = [&](vsl::u32 i) { return static_cast<vsl::u32>(nv.value_payload(nv.entry_value_id(nv.root_entry_id(i)))); };
    check(nv.ref_is_single_name(ref(0), vsl::RefScope::Self) && !nv.ref_is_single_name(ref(1), vsl::RefScope::Self) &&
          nv.ref_is_single_name(ref(2), vsl::RefScope::Self) && nv.ref_leaf_name(ref(2)) == "wrong.Name" &&
          !nv.ref_is_single_name(ref(3), vsl::RefScope::Self) && nv.ref_is_single_name(ref(3), vsl::RefScope::None) &&
          !nv.ref_is_single_name(ref(4), vsl::RefScope::Self) && !nv.ref_is_single_name(ref(5), vsl::RefScope::Self) &&
          !nv.ref_is_single_name(0, vsl::RefScope::None) && !nv.ref_is_single_name(UINT32_MAX, vsl::RefScope::Self),
          "ref_is_single_name checks scope, part count, ordinal and bounds");

    // Mutate A's single-part REFS/PARTS record to carry an ordinal (ordinal = 0) while keeping its name:
    // even on an unverified VslbView::open(), ref_is_single_name must reject part.ordinal != kNoOrdinal.
    {
        auto nb_ord = nb;
        const vsl::u32 nsec = rd32(nb_ord, 12);
        size_t refs_off = 0, chld_off = 0;
        for (vsl::u32 i = 0; i < nsec; ++i) {
            const size_t p = 32 + static_cast<size_t>(i) * 16;
            const char* tag = reinterpret_cast<const char*>(nb_ord.data() + p);
            if (!std::strncmp(tag, "REFS", 4)) refs_off = rd32(nb_ord, p + 8);
            else if (!std::strncmp(tag, "CHLD", 4)) chld_off = rd32(nb_ord, p + 8);
        }
        check(refs_off && chld_off, "REFS/CHLD sections found");
        const vsl::u32 ref_cnt = rd32(nb_ord, refs_off);
        const size_t parts_base = refs_off + 4 + static_cast<size_t>(ref_cnt) * 16;
        const vsl::u32 r0 = ref(0);
        const vsl::u32 poff = rd32(nb_ord, refs_off + 4 + static_cast<size_t>(r0 - 1) * 16 + 4);
        const vsl::u32 pid = rd32(nb_ord, chld_off + 4 + static_cast<size_t>(poff) * 4);
        const size_t part_off = parts_base + 4 + static_cast<size_t>(pid - 1) * 16;
        wr32(nb_ord, part_off + 8, 0u);  // ordinal = 0 (!= kNoOrdinal)
        auto nv_ord = vsl::wire::VslbView::open(nb_ord);
        check(!nv_ord.ref_is_single_name(r0, vsl::RefScope::Self),
              "ref_is_single_name rejects single-part ref with non-kNoOrdinal");
    }

    // H1 regression: TypeKind::Apply and TypeKind::Columns pass open_verified() and decode()
    auto rg = vsl::text::parse_text("package /g\nM : Map<string, int32> = {}\nT : [Row{x, y}] = []\n");
    check(!rg.diags.has_errors(), "Apply/Columns sample parses");
    auto gb = vsl::wire::encode(rg.model, true);
    auto gv = vsl::wire::VslbView::open_verified(gb);
    check(gv.verified(), "VslbView::open_verified accepts TypeKind::Apply and TypeKind::Columns");
    auto gdec = vsl::wire::decode(gb);
    check(gdec.root_entries.size() == 2, "wire::decode validates Apply/Columns model");

    // H3 regression: ROOT with ecnt == 0 and eoff > chld.size() must not UB
    auto empty_m = vsl::text::parse_text("package /empty\n");
    auto eb = vsl::wire::encode(empty_m.model, true);
    const vsl::u32 esec_cnt = rd32(eb, 12);
    for (vsl::u32 i = 0; i < esec_cnt; ++i) {
        const size_t p = 32 + static_cast<size_t>(i) * 16;
        if (!std::strncmp(reinterpret_cast<const char*>(eb.data() + p), "ROOT", 4)) {
            const vsl::u32 root_off = rd32(eb, p + 8);
            wr32(eb, root_off + 12, 99999u);  // eoff out of range while ecnt == 0
            break;
        }
    }
    auto edec = vsl::wire::decode(eb);
    check(edec.root_entries.empty(), "wire::decode handles ecnt==0 with large eoff safely");
}

}  // namespace

int main() {
    test_inflated_counts_are_safe();
    test_truncated_is_rejected();
    test_decode_rejects_hostile_buffers();
    test_decode_budget();
    test_data_ref_validation();
    test_view_verify_and_cycle_rejection();
    std::printf("View safety tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
