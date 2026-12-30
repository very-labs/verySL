#include "vslb_read.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace vsl::wire {
using namespace vslb_detail;

bool is_vslb(std::span<const u8> bytes) {
    return bytes.size() >= 4 && std::memcmp(bytes.data(), kMagic, 4) == 0;
}

HashTable read_hashes(std::span<const u8> bytes) {
    auto sm = parse_sections(bytes);
    HashTable tbl;
    tbl.model_hash = sm.model_hash;
    auto it = sm.map.find("HASH");
    if (it == sm.map.end()) return tbl;
    auto raw = it->second;
    if (raw.size() < 16 || std::memcmp(raw.data(), "HSH1", 4) != 0) {
        throw std::runtime_error("VSLB: bad HASH section");
    }
    u32 ec = read_u32(raw, 4);
    u32 cc = read_u32(raw, 8);
    if (ec == UINT32_MAX || cc == UINT32_MAX ||
        static_cast<size_t>(ec) + static_cast<size_t>(cc) > (raw.size() - 16) / 8) {
        throw std::runtime_error("VSLB: truncated HASH section");
    }
    tbl.entry_hashes.resize(static_cast<size_t>(ec) + 1, 0);
    tbl.container_hashes.resize(static_cast<size_t>(cc) + 1, 0);
    for (u32 i = 0; i < ec; ++i) tbl.entry_hashes[i + 1] = read_u64(raw, 16 + static_cast<size_t>(i) * 8);
    size_t cbase = 16 + static_cast<size_t>(ec) * 8;
    for (u32 i = 0; i < cc; ++i) tbl.container_hashes[i + 1] = read_u64(raw, cbase + static_cast<size_t>(i) * 8);
    return tbl;
}

// ---------------------------------------------------------------------------
// Zero-copy VslbView (O(1) open, zero heap allocations on access)
// ---------------------------------------------------------------------------

VslbView VslbView::open(std::span<const u8> bytes) {
    if (bytes.size() < kHeaderSize) throw std::runtime_error("VslbView: truncated header");
    if (std::memcmp(bytes.data(), kMagic, 4) != 0) throw std::runtime_error("VslbView: bad magic");
    if (read_u16(bytes, 4) != kVersion) throw std::runtime_error("VslbView: unsupported version");

    VslbView v;
    v.flags_ = read_u32(bytes, 8);
    v.model_hash_ = read_u64(bytes, 24);
    v.aligned_ = ((v.flags_ & kFlagAlignedArrays) != 0u) &&
                 ((reinterpret_cast<std::uintptr_t>(bytes.data()) & 15u) == 0u);
    u16 nsec = read_u16(bytes, 12);
    if (bytes.size() < kHeaderSize + static_cast<size_t>(nsec) * kSectionHeaderSize) {
        throw std::runtime_error("VslbView: truncated section table");
    }

    std::span<const u8> root_sec;
    std::span<const u8> cont_sec;
    for (u16 i = 0; i < nsec; ++i) {
        size_t pos = kHeaderSize + static_cast<size_t>(i) * kSectionHeaderSize;
        const char* tag = reinterpret_cast<const char*>(bytes.data() + pos);
        u32 off = read_u32(bytes, pos + 8);
        u32 ln = read_u32(bytes, pos + 12);
        if (static_cast<size_t>(off) + ln > bytes.size()) {
            throw std::runtime_error("VslbView: section out of bounds");
        }
        if ((off & 15u) != 0u) v.aligned_ = false;
        auto sec = bytes.subspan(off, ln);
        if (std::memcmp(tag, "STRT", 4) == 0) v.strt_sec_ = sec;
        else if (std::memcmp(tag, "REFS", 4) == 0) v.refs_sec_ = sec;
        else if (std::memcmp(tag, "TYPE", 4) == 0) v.type_sec_ = sec;
        else if (std::memcmp(tag, "MOUN", 4) == 0) v.moun_sec_ = sec;
        else if (std::memcmp(tag, "ENTR", 4) == 0) v.entr_sec_ = sec;
        else if (std::memcmp(tag, "CONT", 4) == 0) { cont_sec = sec; v.cont_sec_ = sec; }
        else if (std::memcmp(tag, "TAIL", 4) == 0) v.tail_sec_ = sec;
        else if (std::memcmp(tag, "VALU", 4) == 0) v.valu_sec_ = sec;
        else if (std::memcmp(tag, "CHLD", 4) == 0) v.chld_sec_ = sec;
        else if (std::memcmp(tag, "ROOT", 4) == 0) { root_sec = sec; v.root_sec_ = sec; }
        else if (std::memcmp(tag, "META", 4) == 0) {
            if (!v.metadata_sec_.empty() || sec.size() < 4) throw std::runtime_error("VslbView: invalid META section");
            v.metadata_sec_ = sec;
            v.metadata_count_ = read_u32(sec, 0);
            if ((sec.size() - 4) % 4 || (sec.size() - 4) / 4 != v.metadata_count_)
                throw std::runtime_error("VslbView: invalid META count");
        }
        else if (std::memcmp(tag, "HASH", 4) == 0) v.hash_sec_ = sec;
        else if (std::memcmp(tag, "SPAN", 4) == 0) v.span_sec_ = sec;
        else if (std::memcmp(tag, "SRCE", 4) == 0) v.srce_sec_ = sec;
        else if (std::memcmp(tag, "INDX", 4) == 0) v.indx_sec_ = sec;
    }

    if (!v.indx_sec_.empty() && !(v.flags_ & kFlagPositionIndex))
        throw std::runtime_error("VslbView: legacy index; decode and rebuild with list positions");
    if (v.strt_sec_.size() >= 8) {
        v.str_count_ = read_u32(v.strt_sec_, 0);
        v.str_blob_len_ = read_u32(v.strt_sec_, 4);
    }
    if (v.refs_sec_.size() >= 4) {
        v.ref_count_ = read_u32(v.refs_sec_, 0);
        const size_t pbase = 4 + static_cast<size_t>(v.ref_count_) * 16;
        if (pbase <= v.refs_sec_.size() && v.refs_sec_.size() - pbase >= 4) {
            v.parts_base_ = pbase;
            v.part_count_ = read_u32(v.refs_sec_, pbase);
        }
    }
    if (v.type_sec_.size() >= 4) v.type_count_ = read_u32(v.type_sec_, 0);
    if (v.moun_sec_.size() >= 4) v.mount_count_ = read_u32(v.moun_sec_, 0);
    if (v.chld_sec_.size() >= 4) v.chld_count_ = read_u32(v.chld_sec_, 0);
    if (v.entr_sec_.size() >= 4) v.entry_count_ = read_u32(v.entr_sec_, 0);
    if (cont_sec.size() >= 4) v.container_count_ = read_u32(cont_sec, 0);
    if (v.tail_sec_.size() >= 4) v.tail_count_ = read_u32(v.tail_sec_, 0);
    if (v.valu_sec_.size() >= 4) v.value_count_ = read_u32(v.valu_sec_, 0);
    if (root_sec.size() >= 20) {
        v.package_ref_ = read_u32(root_sec, 0);
        v.root_entry_off_ = read_u32(root_sec, 12);
        v.root_entry_cnt_ = read_u32(root_sec, 16);
    }
    return v;
}

VslbView VslbView::open_verified(std::span<const u8> bytes) {
    VslbView v = open(bytes);
    std::string err;
    if (!v.verify(&err)) {
        throw std::runtime_error("VslbView: verification failed: " + err);
    }
    return v;
}

bool VslbView::verify(std::string* err_out) {
    auto fail = [&](std::string_view msg) -> bool {
        verified_ = false;
        if (err_out) *err_out = std::string(msg);
        return false;
    };
    auto check_table = [&](std::span<const u8> sec, u32 cnt, size_t elem_bytes, std::string_view name) -> bool {
        if (sec.size() < 4) return fail(std::string(name) + " section missing or truncated");
        if (cnt == UINT32_MAX || static_cast<size_t>(cnt) > (sec.size() - 4) / elem_bytes) {
            return fail(std::string(name) + " record count exceeds section size");
        }
        return true;
    };
    auto check_range = [&](u32 off, u32 cnt, u32 limit, std::string_view name) -> bool {
        if (cnt == 0) return true;
        if (off > limit || cnt > limit - off) {
            return fail(std::string(name) + " range out of bounds");
        }
        return true;
    };

    // 1. Validate STRT header, monotonic offsets, and blob bounds.
    if (strt_sec_.size() < 8) return fail("STRT section missing or truncated");
    if (str_count_ == UINT32_MAX || static_cast<size_t>(str_count_) > (strt_sec_.size() - 8) / 4) {
        return fail("STRT offset table exceeds section size");
    }
    const size_t str_blob_base = 8 + static_cast<size_t>(str_count_) * 4;
    if (str_blob_len_ > strt_sec_.size() - str_blob_base) {
        return fail("STRT blob length exceeds section size");
    }
    u32 prev_str_off = 0;
    for (u32 i = 0; i < str_count_; ++i) {
        const u32 off = read_u32(strt_sec_, 8 + static_cast<size_t>(i) * 4);
        if (off < prev_str_off || off > str_blob_len_) {
            return fail("STRT string offset out of bounds or non-monotonic");
        }
        prev_str_off = off;
    }

    // 2. Validate core record tables.
    if (!check_table(chld_sec_, chld_count_, 4, "CHLD")) return false;
    if (!check_table(refs_sec_, ref_count_, 16, "REFS")) return false;
    const size_t pbase = 4 + static_cast<size_t>(ref_count_) * 16;
    if (refs_sec_.size() - pbase < 4) return fail("PARTS header truncated");
    const u32 pcnt = read_u32(refs_sec_, pbase);
    if (pcnt == UINT32_MAX || static_cast<size_t>(pcnt) > (refs_sec_.size() - pbase - 4) / 16) {
        return fail("PARTS record count exceeds REFS section size");
    }
    parts_base_ = pbase;
    part_count_ = pcnt;

    if (!check_table(type_sec_, type_count_, 32, "TYPE")) return false;
    if (!check_table(valu_sec_, value_count_, 16, "VALU")) return false;
    if (!check_table(tail_sec_, tail_count_, 32, "TAIL")) return false;
    if (!check_table(moun_sec_, mount_count_, 16, "MOUN")) return false;
    if (!check_table(cont_sec_, container_count_, 16, "CONT")) return false;
    if (!check_table(entr_sec_, entry_count_, 32, "ENTR")) return false;
    if (root_sec_.size() < 28) return fail("ROOT section missing or truncated");

    auto chld_word = [&](u32 idx) -> u32 {
        return read_u32(chld_sec_, 4 + static_cast<size_t>(idx) * 4);
    };

    // 3. Validate REFS and PARTS indices.
    for (u32 i = 1; i <= ref_count_; ++i) {
        const size_t o = 4 + static_cast<size_t>(i - 1) * 16;
        const u32 poff = read_u32(refs_sec_, o + 4);
        const u32 pcnt_r = read_u32(refs_sec_, o + 8);
        if (!check_range(poff, pcnt_r, chld_count_, "REFS parts")) return false;
        for (u32 j = 0; j < pcnt_r; ++j) {
            const u32 pid = chld_word(poff + j);
            if (pid == kNullId || pid > part_count_) return fail("REFS part id out of bounds");
        }
    }
    for (u32 i = 1; i <= part_count_; ++i) {
        const size_t o = parts_base_ + 4 + static_cast<size_t>(i - 1) * 16;
        const u32 name_sid = read_u32(refs_sec_, o + 4);
        if (name_sid >= str_count_) return fail("PARTS name StringId out of bounds");
        if (read_u32(refs_sec_, o + 8) != kNoOrdinal && (name_sid || (read_u32(refs_sec_, o) & 0x100u)))
            return fail("PARTS invalid list index");
    }

    // 3b. Validate TYPE and MOUN records.
    for (u32 i = 1; i <= type_count_; ++i) {
        const size_t o = 4 + static_cast<size_t>(i - 1) * 32;
        const auto kind = static_cast<TypeKind>(read_u32(type_sec_, o));
        const u32 a = read_u32(type_sec_, o + 4);
        const u32 b = read_u32(type_sec_, o + 8);
        const u32 c = read_u32(type_sec_, o + 12);
        if (kind == TypeKind::Named) {
            if (a > ref_count_) return fail("TYPE Named RefId out of bounds");
        } else if (kind == TypeKind::Seq) {
            if (a > type_count_) return fail("TYPE Seq elem TypeId out of bounds");
        } else if (kind == TypeKind::Apply) {
            if (a > type_count_ || !check_range(b, c, chld_count_, "TYPE Apply args")) {
                return fail("TYPE Apply out of bounds");
            }
            for (u32 j = 0; j < c; ++j) {
                if (chld_word(b + j) > type_count_) return fail("TYPE Apply arg TypeId out of bounds");
            }
        } else if (kind == TypeKind::Columns) {
            if (a > type_count_ || !check_range(b, c, chld_count_, "TYPE Columns")) {
                return fail("TYPE Columns out of bounds");
            }
            for (u32 j = 0; j < c; ++j) {
                if (chld_word(b + j) >= str_count_) return fail("TYPE Columns name StringId out of bounds");
            }
        } else if (kind == TypeKind::Function) {
            if (!check_range(a, b, chld_count_, "TYPE Function params") || c > type_count_) {
                return fail("TYPE Function out of bounds");
            }
            for (u32 j = 0; j < b; ++j) {
                if (chld_word(a + j) > type_count_) return fail("TYPE Function param TypeId out of bounds");
            }
        }
    }
    for (u32 i = 1; i <= mount_count_; ++i) {
        const size_t o = 4 + static_cast<size_t>(i - 1) * 16;
        const u32 path = read_u32(moun_sec_, o);
        const u32 fl = read_u32(moun_sec_, o + 4);
        const auto pk = static_cast<MountPayloadKind>((fl >> 1) & 3u);
        const u32 payload = read_u32(moun_sec_, o + 8);
        if (path > ref_count_) return fail("MOUN path RefId out of bounds");
        if ((fl & 1u) && (!path || pk != MountPayloadKind::None || payload)) return fail("MOUN malformed reference");
        if (pk == MountPayloadKind::Value && payload > value_count_) return fail("MOUN ValueId out of bounds");
        if (pk == MountPayloadKind::Container && payload > container_count_) return fail("MOUN ContainerId out of bounds");
        if (pk == MountPayloadKind::Mount && payload > mount_count_) return fail("MOUN MountId out of bounds");
    }

    // 4. Validate VALU payloads.
    for (u32 i = 1; i <= value_count_; ++i) {
        const size_t o = 4 + static_cast<size_t>(i - 1) * 16;
        const auto kind = static_cast<ValueKind>(read_u32(valu_sec_, o));
        const u32 lo = read_u32(valu_sec_, o + 4);
        if (kind == ValueKind::String) {
            if (lo >= str_count_) return fail("VALU StringId out of bounds");
        } else if (kind == ValueKind::DataRef) {
            if (read_u32(valu_sec_, o + 8) != 4) return fail("VALU invalid DataRef length");
            if (!check_range(lo, 4, chld_count_, "VALU DataRef")) return false;
            for (u32 j : {0u, 2u, 3u})
                if (chld_word(lo + j) >= str_count_) return fail("VALU DataRef StringId out of bounds");
            const u32 params = chld_word(lo + 1);
            if (params > container_count_) return fail("VALU DataRef ContainerId out of bounds");
            if (params && container_kind(params) != ContainerKind::Paren) return fail("VALU invalid DataRef parameters");
        } else if (kind == ValueKind::Ref || kind == ValueKind::Eval) {
            if (lo > ref_count_) return fail("VALU RefId out of bounds");
        } else if (kind == ValueKind::Container) {
            if (lo > container_count_) return fail("VALU ContainerId out of bounds");
        } else if (kind == ValueKind::Mount) {
            if (lo > mount_count_) return fail("VALU MountId out of bounds");
        } else if (kind == ValueKind::Entry) {
            if (lo > entry_count_) return fail("VALU EntryId out of bounds");
        }
    }

    // 5. Validate TAIL references and Typed-chain acyclicity.
    for (u32 i = 1; i <= tail_count_; ++i) {
        const size_t o = 4 + static_cast<size_t>(i - 1) * 32;
        const auto kind = static_cast<TailKind>(read_u32(tail_sec_, o));
        const u32 a = read_u32(tail_sec_, o + 4);
        const u32 b = read_u32(tail_sec_, o + 8);
        const u32 c = read_u32(tail_sec_, o + 12);
        if (kind == TailKind::Typed) {
            if (a > type_count_ || b > tail_count_) return fail("TAIL Typed id out of bounds");
        } else if (kind == TailKind::Bind || kind == TailKind::In || kind == TailKind::Bare) {
            if (a > value_count_) return fail("TAIL ValueId out of bounds");
        } else if (kind == TailKind::Body) {
            if (a > container_count_) return fail("TAIL Body ContainerId out of bounds");
        } else if (kind == TailKind::Out) {
            if (!check_range(a, b, chld_count_, "TAIL Out targets")) return false;
            for (u32 j = 0; j < b; ++j) {
                if (chld_word(a + j) > ref_count_) return fail("TAIL Out target RefId out of bounds");
            }
            if (c > container_count_) return fail("TAIL Out ContainerId out of bounds");
        } else if (kind == TailKind::InOut) {
            if (a > ref_count_) return fail("TAIL InOut RefId out of bounds");
        }
    }
    for (u32 i = 1; i <= tail_count_; ++i) {
        u32 cur = i;
        for (int hops = 0; cur != kNullId; ++hops) {
            if (hops >= 8) return fail("TAIL Typed chain cycle or depth exceeded");
            const size_t o = 4 + static_cast<size_t>(cur - 1) * 32;
            if (static_cast<TailKind>(read_u32(tail_sec_, o)) != TailKind::Typed) break;
            cur = read_u32(tail_sec_, o + 8);
        }
    }

    // 6. Validate CONT child entry slices.
    for (u32 i = 1; i <= container_count_; ++i) {
        const size_t o = 4 + static_cast<size_t>(i - 1) * 16;
        const u32 eoff = read_u32(cont_sec_, o + 4);
        const u32 ecnt = read_u32(cont_sec_, o + 8);
        if (!check_range(eoff, ecnt, chld_count_, "CONT entries")) return false;
        for (u32 j = 0; j < ecnt; ++j) {
            const u32 eid = chld_word(eoff + j);
            if (eid == kNullId || eid > entry_count_) return fail("CONT child EntryId out of bounds");
        }
    }

    // 7. Validate ENTR fields.
    for (u32 i = 1; i <= entry_count_; ++i) {
        const size_t o = 4 + static_cast<size_t>(i - 1) * 32;
        const u32 head = read_u32(entr_sec_, o);
        const u32 ta_off = read_u32(entr_sec_, o + 4);
        const u32 ta_cnt = read_u32(entr_sec_, o + 8);
        const u32 params = read_u32(entr_sec_, o + 12);
        const u32 tail = read_u32(entr_sec_, o + 16);
        const u32 m_off = read_u32(entr_sec_, o + 20);
        const u32 m_cnt = read_u32(entr_sec_, o + 24);
        if (head > ref_count_) return fail("ENTR head RefId out of bounds");
        if (!check_range(ta_off, ta_cnt, chld_count_, "ENTR typeargs")) return false;
        for (u32 j = 0; j < ta_cnt; ++j) {
            const u32 tid = chld_word(ta_off + j);
            if (tid == kNullId || tid > type_count_) return fail("ENTR typearg TypeId out of bounds");
        }
        if (params > container_count_) return fail("ENTR params ContainerId out of bounds");
        if (tail > tail_count_) return fail("ENTR TailId out of bounds");
        if (!check_range(m_off, m_cnt, chld_count_, "ENTR mounts")) return false;
        for (u32 j = 0; j < m_cnt; ++j) {
            const u32 mid = chld_word(m_off + j);
            if (mid == kNullId || mid > mount_count_) return fail("ENTR MountId out of bounds");
        }
    }

    // 8. Validate ROOT.
    const u32 uoff = read_u32(root_sec_, 4);
    const u32 ucnt = read_u32(root_sec_, 8);
    const u32 pm_off = read_u32(root_sec_, 20);
    const u32 pm_cnt = read_u32(root_sec_, 24);
    if (package_ref_ > ref_count_) return fail("ROOT package RefId out of bounds");
    if (ucnt > 0 && (uoff > chld_count_ || ucnt > (chld_count_ - uoff) / 3)) {
        return fail("ROOT usings range out of bounds");
    }
    if (!check_range(root_entry_off_, root_entry_cnt_, chld_count_, "ROOT entries")) return false;
    if (!check_range(pm_off, pm_cnt, chld_count_, "ROOT package mounts")) return false;
    for (u32 i = 0; i < root_entry_cnt_; ++i) {
        const u32 eid = chld_word(root_entry_off_ + i);
        if (eid == kNullId || eid > entry_count_) return fail("ROOT EntryId out of bounds");
    }

    // 8b. Validate optional HASH and INDX sections if present.
    if (!hash_sec_.empty()) {
        if (hash_sec_.size() < 16) return fail("HASH section truncated");
        const u32 ec = read_u32(hash_sec_, 4);
        if (static_cast<size_t>(ec) > (hash_sec_.size() - 16) / 8) {
            return fail("HASH entry count exceeds section size");
        }
    }
    if (!indx_sec_.empty()) {
        if (indx_sec_.size() < 8) return fail("INDX section truncated");
        if (std::memcmp(indx_sec_.data(), "IDX1", 4) == 0) {
            const u32 n = read_u32(indx_sec_, 4);
            if (indx_sec_.size() < 12 || static_cast<size_t>(n) > (indx_sec_.size() - 12) / 8) {
                return fail("INDX IDX1 table truncated");
            }
            for (u32 i = 0; i < n; ++i) {
                const u32 eid = read_u32(indx_sec_, 12 + static_cast<size_t>(i) * 8 + 4);
                if (eid > entry_count_) return fail("INDX IDX1 EntryId out of bounds");
            }
        } else if (std::memcmp(indx_sec_.data(), "IDX2", 4) == 0) {
            if (indx_sec_.size() < 16) return fail("INDX IDX2 header truncated");
            const u32 cap = read_u32(indx_sec_, 4);
            if (static_cast<size_t>(cap) > (indx_sec_.size() - 16) / 12) {
                return fail("INDX IDX2 table truncated");
            }
            for (u32 i = 0; i < cap; ++i) {
                const u32 eid = read_u32(indx_sec_, 16 + static_cast<size_t>(i) * 12 + 8);
                if (eid > entry_count_) return fail("INDX IDX2 EntryId out of bounds");
            }
        }
    }

    // 9. Prove entry -> body container -> child entry hierarchy is a strict tree (in-degree <= 1),
    // preventing both cycles and exponential diamond-DAG traversal blowup.
    std::vector<u8> visited(static_cast<size_t>(entry_count_) + 1, 0);
    for (u32 i = 0; i < metadata_count_; ++i) {
        const u32 id = metadata_decl_id(i);
        if (!id || visited[id]) return fail("META invalid or duplicate declaration EntryId");
        visited[id] = 1;
        const size_t o = 4 + static_cast<size_t>(id - 1) * 32;
        const u32 head = entry_head_ref(id);
        if (!head || read_u32(entr_sec_, o + 8) || entry_params_container(id) ||
            entry_tail(id) || !entry_mount_count(id)) return fail("META invalid declaration");
        const size_t ro = 4 + static_cast<size_t>(head - 1) * 16;
        if (read_u32(refs_sec_, ro) != static_cast<u32>(RefScope::None) || read_u32(refs_sec_, ro + 8) != 1)
            return fail("META declaration name must be local");
        const u32 pid = chld_word(read_u32(refs_sec_, ro + 4));
        const size_t po = parts_base_ + 4 + static_cast<size_t>(pid - 1) * 16;
        if (read_u32(refs_sec_, po + 8) != kNoOrdinal) return fail("META declaration name cannot be ordinal");
    }
    struct DfsFrame { u32 eid; u32 off; u32 cnt; u32 idx; };
    std::vector<DfsFrame> stack;
    stack.reserve(64);
    for (u32 r = 0; r < root_entry_cnt_; ++r) {
        const u32 root_eid = chld_word(root_entry_off_ + r);
        if (visited[root_eid] != 0) return fail("ENTR hierarchy contains duplicate root or cycle");
        const u32 body = unchecked_entry_body_container(root_eid);
        u32 boff = 0, bcnt = 0;
        if (body != kNullId) unchecked_container_span(body, boff, bcnt);
        visited[root_eid] = 1;
        stack.push_back({root_eid, boff, bcnt, 0});
        while (!stack.empty()) {
            auto& top = stack.back();
            if (top.idx < top.cnt) {
                const u32 child = chld_word(top.off + top.idx++);
                if (visited[child] != 0) {
                    return fail("ENTR container hierarchy contains a cycle or shared-node DAG");
                }
                const u32 cbody = unchecked_entry_body_container(child);
                u32 coff = 0, ccnt = 0;
                if (cbody != kNullId) unchecked_container_span(cbody, coff, ccnt);
                visited[child] = 1;
                stack.push_back({child, coff, ccnt, 0});
            } else {
                stack.pop_back();
            }
        }
    }

    verified_ = true;
    return true;
}

u32 VslbView::unchecked_chld_at(u32 idx) const noexcept {
    return read_u32(chld_sec_, 4 + static_cast<size_t>(idx) * 4);
}

u32 VslbView::unchecked_entry_body_container(u32 entry_id) const noexcept {
    u32 tid = read_u32(entr_sec_, 4 + static_cast<size_t>(entry_id - 1) * 32 + 16);
    while (tid != kNullId) {
        const size_t o = 4 + static_cast<size_t>(tid - 1) * 32;
        const auto kind = static_cast<TailKind>(read_u32(tail_sec_, o));
        if (kind == TailKind::Body) return read_u32(tail_sec_, o + 4);
        if (kind == TailKind::Out) return read_u32(tail_sec_, o + 12);
        if (kind == TailKind::Typed) {
            tid = read_u32(tail_sec_, o + 8);
            continue;
        }
        if (kind == TailKind::Bind || kind == TailKind::In || kind == TailKind::Bare) {
            const u32 vid = read_u32(tail_sec_, o + 4);
            if (vid == kNullId) return kNullId;
            const size_t vo = 4 + static_cast<size_t>(vid - 1) * 16;
            if (static_cast<ValueKind>(read_u32(valu_sec_, vo)) == ValueKind::Container) {
                return read_u32(valu_sec_, vo + 4);
            }
            return kNullId;
        }
        return kNullId;
    }
    return kNullId;
}

void VslbView::unchecked_container_span(u32 container_id, u32& out_off, u32& out_cnt) const noexcept {
    const size_t o = 4 + static_cast<size_t>(container_id - 1) * 16;
    out_off = read_u32(cont_sec_, o + 4);
    out_cnt = read_u32(cont_sec_, o + 8);
}

std::string_view VslbView::ref_leaf_name(u32 ref_id) const {
    if (ref_id == kNullId || ref_id > ref_count_) return {};
    const size_t ro = 4 + static_cast<size_t>(ref_id - 1) * 16;
    if (ro + 16 > refs_sec_.size()) return {};
    const u32 poff = read_u32(refs_sec_, ro + 4);
    const u32 pcnt = read_u32(refs_sec_, ro + 8);
    if (pcnt == 0) return {};
    const size_t chld_at = 4 + (static_cast<size_t>(poff) + pcnt - 1) * 4;
    if (chld_at + 4 > chld_sec_.size()) return {};
    const u32 pid = read_u32(chld_sec_, chld_at);
    if (pid == kNullId || pid > part_count_) return {};
    const size_t po = parts_base_ + 4 + static_cast<size_t>(pid - 1) * 16;
    if (po + 16 > refs_sec_.size()) return {};
    const u32 sid = read_u32(refs_sec_, po + 4);
    return string_at(sid);
}

std::string_view VslbView::entry_name(u32 entry_id) const {
    return ref_leaf_name(entry_head_ref(entry_id));
}

bool VslbView::entry_has_local_name(u32 entry_id) const {
    return ref_is_single_name(entry_head_ref(entry_id), RefScope::None);
}

bool VslbView::ref_is_single_name(u32 ref, RefScope scope) const {
    if (!ref || ref > ref_count_) return false;
    const size_t off = 4 + static_cast<size_t>(ref - 1) * 16;
    if (off + 16 > refs_sec_.size() || read_u32(refs_sec_, off) != static_cast<u32>(scope) ||
        read_u32(refs_sec_, off + 8) != 1) return false;
    const u32 poff = read_u32(refs_sec_, off + 4);
    const size_t chld_at = 4 + static_cast<size_t>(poff) * 4;
    if (chld_at + 4 > chld_sec_.size()) return false;
    const u32 pid = read_u32(chld_sec_, chld_at);
    if (pid == kNullId || pid > part_count_) return false;
    const size_t po = parts_base_ + 4 + static_cast<size_t>(pid - 1) * 16;
    if (po + 16 > refs_sec_.size()) return false;
    return read_u32(refs_sec_, po + 8) == kNoOrdinal && !string_at(read_u32(refs_sec_, po + 4)).empty();
}

std::string_view VslbView::entry_type_name(u32 entry_id) const {
    const u32 tid = entry_tail(entry_id);
    if (tid == kNullId) return {};
    if (static_cast<TailKind>(tail_kind(tid)) != TailKind::Typed) return {};
    const u32 type_id = tail_field_a(tid);
    if (type_id == kNullId || type_id > type_count_) return {};
    const size_t to = 4 + static_cast<size_t>(type_id - 1) * 32;
    if (to + 16 > type_sec_.size()) return {};
    if (static_cast<TypeKind>(read_u32(type_sec_, to)) != TypeKind::Named) return {};
    const u32 ref_id = read_u32(type_sec_, to + 4);
    return ref_leaf_name(ref_id);
}

u32 VslbView::entry_mount_count(u32 entry_id) const {
    if (entry_id == kNullId || entry_id > entry_count_) return 0;
    const size_t at = 4 + static_cast<size_t>(entry_id - 1) * 32 + 24;
    if (at + 4 > entr_sec_.size()) return 0;
    return read_u32(entr_sec_, at);
}

u32 VslbView::entry_mount_at(u32 entry_id, u32 index) const {
    if (entry_id == kNullId || entry_id > entry_count_) return kNullId;
    const size_t base = 4 + static_cast<size_t>(entry_id - 1) * 32;
    if (base + 28 > entr_sec_.size()) return kNullId;
    const u32 moff = read_u32(entr_sec_, base + 20);
    const u32 mcnt = read_u32(entr_sec_, base + 24);
    if (index >= mcnt) return kNullId;
    const size_t at = 4 + (static_cast<size_t>(moff) + index) * 4;
    if (at + 4 > chld_sec_.size()) return kNullId;
    return read_u32(chld_sec_, at);
}

u32 VslbView::metadata_decl_id(u32 index) const {
    if (index >= metadata_count_) return kNullId;
    const u32 id = read_u32(metadata_sec_, 4 + static_cast<size_t>(index) * 4);
    return id <= entry_count_ ? id : kNullId;
}

bool VslbView::mount_is_ref(u32 mount_id) const {
    if (!mount_id || mount_id > mount_count_) return false;
    const size_t flags = 8 + static_cast<size_t>(mount_id - 1) * 16;
    return flags + 4 <= moun_sec_.size() && (read_u32(moun_sec_, flags) & 1u);
}

std::string_view VslbView::mount_name(u32 mount_id) const {
    if (mount_id == kNullId || mount_id > mount_count_) return {};
    const size_t mo = 4 + static_cast<size_t>(mount_id - 1) * 16;
    if (mo + 4 > moun_sec_.size()) return {};
    return ref_leaf_name(read_u32(moun_sec_, mo));
}

bool VslbView::entry_has_mount(u32 entry_id, std::string_view name) const {
    struct Frame { u32 id, index, count; };
    std::array<Frame, 129> stack;
    stack[0] = {entry_id, 0, entry_mount_count(entry_id)};
    size_t depth = 1;
    size_t budget = 1048576;
    while (depth) {
        auto& frame = stack[depth - 1];
        if (frame.index == frame.count) { --depth; continue; }
        if (!budget--) return false;
        const u32 mid = entry_mount_at(frame.id, frame.index++);
        if (!mid || mid > mount_count_) return false;
        const size_t mo = 4 + static_cast<size_t>(mid - 1) * 16;
        if (mo + 8 > moun_sec_.size()) return false;
        const u32 path_ref = read_u32(moun_sec_, mo);
        if (!mount_is_ref(mid)) {
            if (name.empty() ? !path_ref : ref_leaf_name(path_ref) == name) return true;
            continue;
        }
        if (!path_ref || path_ref > ref_count_ || depth == stack.size()) continue;
        const size_t ro = 4 + static_cast<size_t>(path_ref - 1) * 16;
        if (ro + 16 > refs_sec_.size() || read_u32(refs_sec_, ro) != static_cast<u32>(RefScope::None) ||
            read_u32(refs_sec_, ro + 8) != 1) continue;
        auto ref_quoted = [&](u32 ref_id) -> bool {
            if (!ref_id || ref_id > ref_count_) return false;
            const size_t r = 4 + static_cast<size_t>(ref_id - 1) * 16;
            if (r + 16 > refs_sec_.size()) return false;
            const u32 poff = read_u32(refs_sec_, r + 4);
            const u32 pcnt = read_u32(refs_sec_, r + 8);
            if (!pcnt) return false;
            const size_t ca = 4 + (static_cast<size_t>(poff) + pcnt - 1) * 4;
            if (ca + 4 > chld_sec_.size()) return false;
            const u32 pid = read_u32(chld_sec_, ca);
            if (!pid || pid > part_count_) return false;
            const size_t po = parts_base_ + 4 + static_cast<size_t>(pid - 1) * 16;
            return po + 16 <= refs_sec_.size() && (read_u32(refs_sec_, po) & 0x100u) != 0;
        };
        const auto symbol = ref_leaf_name(path_ref);
        const bool sym_quoted = ref_quoted(path_ref);
        for (u32 i = 0; i < metadata_count_; ++i) {
            if (!budget--) return false;
            const u32 id = metadata_decl_id(i);
            if (!id || entry_name(id) != symbol || ref_quoted(entry_head_ref(id)) != sym_quoted) continue;
            for (size_t j = 0; j < depth; ++j) if (stack[j].id == id) return false;
            stack[depth++] = {id, 0, entry_mount_count(id)};
            break;
        }
    }
    return false;
}

u32 VslbView::entry_value_id(u32 entry_id) const {
    u32 tid = entry_tail(entry_id);
    for (int guard = 0; guard < 8 && tid != kNullId; ++guard) {
        const auto kind = static_cast<TailKind>(tail_kind(tid));
        if (kind == TailKind::Bind || kind == TailKind::In || kind == TailKind::Bare) {
            return tail_field_a(tid);
        }
        if (kind == TailKind::Typed) {
            tid = tail_field_b(tid);
            continue;
        }
        return kNullId;
    }
    return kNullId;
}

std::string_view VslbView::string_at(u32 string_id) const {
    // The counts and offsets inside the buffer are attacker-controlled once the file
    // is mmap'd, so every read is checked against the section before it happens: a
    // corrupt artifact must yield an empty view, never a read past the mapping.
    if (string_id >= str_count_) return {};
    const size_t off_base = 8 + static_cast<size_t>(str_count_) * 4;
    if (off_base > strt_sec_.size()) return {};
    const size_t o_off = 8 + static_cast<size_t>(string_id) * 4;
    if (o_off + 4 > strt_sec_.size()) return {};
    const u32 o = read_u32(strt_sec_, o_off);
    u32 end = str_blob_len_;
    if (string_id + 1 < str_count_) {
        const size_t e_off = 8 + static_cast<size_t>(string_id + 1) * 4;
        if (e_off + 4 > strt_sec_.size()) return {};
        end = read_u32(strt_sec_, e_off);
    }
    if (end < o) return {};
    if (off_base + o > strt_sec_.size()) return {};
    if (static_cast<size_t>(end - o) > strt_sec_.size() - (off_base + o)) return {};
    return std::string_view(reinterpret_cast<const char*>(strt_sec_.data() + off_base + o),
                            end - o);
}

namespace {

// Record widths in words. CONT/TAIL/VALU are 1-based tables behind a count word; CHLD
// is 0-based and its count word counts words, not records.
constexpr size_t kEntryWords = 8;
constexpr size_t kContWords = 4;
constexpr size_t kTailWords = 8;
constexpr size_t kValueWords = 4;

bool fits(std::span<const u8> sec, size_t off, size_t bytes) {
    return off <= sec.size() && bytes <= sec.size() - off;
}

u32 word_at(std::span<const u8> sec, size_t at, u32 fallback) {
    if (!fits(sec, at, 4)) return fallback;
    return read_u32(sec, at);
}

}  // namespace

u32 VslbView::entry_tail(u32 entry_id) const {
    if (entry_id == 0 || entry_id > entry_count_) return kNullId;
    return word_at(entr_sec_, 4 + static_cast<size_t>(entry_id - 1) * kEntryWords * 4 + 16, kNullId);
}

u32 VslbView::entry_params_container(u32 entry_id) const {
    if (entry_id == 0 || entry_id > entry_count_) return kNullId;
    return word_at(entr_sec_, 4 + static_cast<size_t>(entry_id - 1) * kEntryWords * 4 + 12, kNullId);
}

u32 VslbView::tail_kind(u32 tail_id) const {
    if (tail_id == 0 || tail_id > tail_count_) return 0;
    return word_at(tail_sec_, 4 + static_cast<size_t>(tail_id - 1) * kTailWords * 4, 0);
}

u32 VslbView::tail_field_a(u32 tail_id) const {
    if (tail_id == 0 || tail_id > tail_count_) return kNullId;
    return word_at(tail_sec_, 4 + static_cast<size_t>(tail_id - 1) * kTailWords * 4 + 4, kNullId);
}

u32 VslbView::tail_field_b(u32 tail_id) const {
    if (tail_id == 0 || tail_id > tail_count_) return 0;
    return word_at(tail_sec_, 4 + static_cast<size_t>(tail_id - 1) * kTailWords * 4 + 8, 0);
}

u32 VslbView::value_kind(u32 value_id) const {
    if (value_id == 0 || value_id > value_count_) return 0;
    return word_at(valu_sec_, 4 + static_cast<size_t>(value_id - 1) * kValueWords * 4, 0);
}

u64 VslbView::value_payload(u32 value_id) const {
    if (value_id == 0 || value_id > value_count_) return 0;
    const size_t at = 4 + static_cast<size_t>(value_id - 1) * kValueWords * 4 + 4;
    if (!fits(valu_sec_, at, 8)) return 0;
    return read_u64(valu_sec_, at);
}

u32 VslbView::tail_body_container(u32 tail_id) const {
    // `Name { ... }` is a Bind tail whose value is a Container, and a Typed tail can sit
    // in front of it, so this follows a short chain rather than assuming one hop. The
    // bound rejects a cycle in a corrupt buffer.
    for (int guard = 0; guard < 8 && tail_id != kNullId; ++guard) {
        const auto kind = static_cast<TailKind>(tail_kind(tail_id));
        if (kind == TailKind::Body) return tail_field_a(tail_id);
        if (kind == TailKind::Out)
            return word_at(tail_sec_, 4 + static_cast<size_t>(tail_id - 1) * kTailWords * 4 + 12, 0);
        if (kind == TailKind::Typed) { tail_id = tail_field_b(tail_id); continue; }
        if (kind == TailKind::Bind || kind == TailKind::In || kind == TailKind::Bare) {
            const u32 val = tail_field_a(tail_id);
            if (static_cast<ValueKind>(value_kind(val)) == ValueKind::Container) {
                return static_cast<u32>(value_payload(val));
            }
            return kNullId;
        }
        return kNullId;
    }
    return kNullId;
}

ContainerKind VslbView::container_kind(u32 container_id) const {
    if (!container_id || container_id > container_count_) return ContainerKind::Brace;
    const size_t base = 4 + static_cast<size_t>(container_id - 1) * kContWords * 4;
    return static_cast<ContainerKind>(word_at(cont_sec_, base, 0) & 0xffu);
}

u32 VslbView::container_entry_count(u32 container_id) const {
    if (container_id == 0 || container_id > container_count_) return 0;
    return word_at(cont_sec_, 4 + static_cast<size_t>(container_id - 1) * kContWords * 4 + 8, 0);
}

u32 VslbView::container_entry_at(u32 container_id, u32 index) const {
    if (container_id == 0 || container_id > container_count_) return kNullId;
    const size_t base = 4 + static_cast<size_t>(container_id - 1) * kContWords * 4;
    if (!fits(cont_sec_, base, kContWords * 4)) return kNullId;
    const u32 off = read_u32(cont_sec_, base + 4);
    const u32 cnt = read_u32(cont_sec_, base + 8);
    if (index >= cnt) return kNullId;
    return word_at(chld_sec_, 4 + (static_cast<size_t>(off) + index) * 4, kNullId);
}

u64 VslbView::entry_hash_at(u32 entry_id) const {
    if (hash_sec_.size() < 16 || entry_id == 0) return 0;
    u32 ec = read_u32(hash_sec_, 4);
    if (entry_id > ec) return 0;
    const size_t at = 16 + static_cast<size_t>(entry_id - 1) * 8;
    if (at + 8 > hash_sec_.size()) return 0;  // corrupt or truncated HASH
    return read_u64(hash_sec_, at);
}

u32 VslbView::root_entry_id(u32 idx) const {
    if (idx >= root_entry_cnt_) return kNullId;
    const size_t at = 4 + (static_cast<size_t>(root_entry_off_) + idx) * 4;
    if (at + 4 > chld_sec_.size()) return kNullId;  // corrupt or truncated CHLD
    return read_u32(chld_sec_, at);
}

u32 VslbView::entry_head_ref(u32 entry_id) const {
    if (entry_id == 0 || entry_id > entry_count_) return kNullId;
    const size_t at = 4 + static_cast<size_t>(entry_id - 1) * 32;
    if (at + 4 > entr_sec_.size()) return kNullId;  // corrupt or truncated ENTR
    return read_u32(entr_sec_, at);
}

u32 VslbView::span_count() const {
    if (span_sec_.size() < 8 || std::memcmp(span_sec_.data(), "SPN1", 4) != 0) return 0;
    return read_u32(span_sec_, 4);
}

Span VslbView::span_at(u32 span_id) const {
    if (span_id >= span_count()) return {};
    size_t o = 40 + static_cast<size_t>(span_id) * 16;
    if (o + 16 > span_sec_.size()) return {};
    return Span{read_u32(span_sec_, o), read_u32(span_sec_, o + 4),
                read_u32(span_sec_, o + 8), read_u32(span_sec_, o + 12)};
}

std::string_view VslbView::source() const {
    if (srce_sec_.empty()) return {};
    return std::string_view(reinterpret_cast<const char*>(srce_sec_.data()), srce_sec_.size());
}

u32 VslbView::index_count() const {
    if (indx_sec_.size() < 8) return 0;
    if (std::memcmp(indx_sec_.data(), "IDX1", 4) == 0) return read_u32(indx_sec_, 4);
    if (indx_sec_.size() >= 12 && std::memcmp(indx_sec_.data(), "IDX2", 4) == 0) {
        return read_u32(indx_sec_, 8);
    }
    return 0;
}

u32 VslbView::find_entry(std::string_view address) const {
    if (indx_sec_.size() < 8) return kNullId;
    if (std::memcmp(indx_sec_.data(), "IDX1", 4) == 0) {
        u32 n = read_u32(indx_sec_, 4);
        if (n == 0 || indx_sec_.size() < 12 + static_cast<size_t>(n) * 8) return kNullId;
        u32 lo = 0, hi = n;
        while (lo < hi) {
            u32 mid = lo + (hi - lo) / 2;
            size_t o = 12 + static_cast<size_t>(mid) * 8;
            std::string_view key = string_at(read_u32(indx_sec_, o));
            if (key < address) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= n) return kNullId;
        size_t o = 12 + static_cast<size_t>(lo) * 8;
        if (string_at(read_u32(indx_sec_, o)) != address) return kNullId;
        return read_u32(indx_sec_, o + 4);
    }
    if (indx_sec_.size() >= 12 && std::memcmp(indx_sec_.data(), "IDX2", 4) == 0) {
        u32 cap = read_u32(indx_sec_, 4);
        u32 n = read_u32(indx_sec_, 8);
        if (cap == 0 || (cap & (cap - 1)) != 0) return kNullId;
        if (n == 0 || indx_sec_.size() < 16 + static_cast<size_t>(cap) * 12) return kNullId;
        u32 h = hash_address(address);
        u32 mask = cap - 1;
        for (u32 probe = 0; probe < cap; ++probe) {
            size_t o = 16 + static_cast<size_t>((h + probe) & mask) * 12;
            u32 sh = read_u32(indx_sec_, o);
            u32 sid = read_u32(indx_sec_, o + 4);
            u32 eid = read_u32(indx_sec_, o + 8);
            if (eid == 0) return kNullId;
            if (sh == h && string_at(sid) == address) return eid;
        }
    }
    return kNullId;
}

// ---------------------------------------------------------------------------
// Cross-platform read-only MmapFile
// ---------------------------------------------------------------------------

MmapFile MmapFile::open(const std::string& path) {
    MmapFile file;
    file.mapping_.emplace(std::u8string(path.begin(), path.end()));
    return file;
}
} // namespace vsl::wire
