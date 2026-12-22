#include "vsl/rules/command_view.hpp"

#include <cstring>

namespace vsl::rules {

namespace {

u16 read_u16_le(const u8* p) noexcept {
    return static_cast<u16>(static_cast<u16>(p[0]) | (static_cast<u16>(p[1]) << 8u));
}

u32 read_u32_le(const u8* p) noexcept {
    return static_cast<u32>(p[0]) |
           (static_cast<u32>(p[1]) << 8u) |
           (static_cast<u32>(p[2]) << 16u) |
           (static_cast<u32>(p[3]) << 24u);
}

bool decode_one_record(std::span<const u8> payload,
                       size_t& pos,
                       CommandView& out,
                       const char** err_cstr) noexcept {
    if (pos >= payload.size()) {
        if (err_cstr) *err_cstr = "truncated command stream: unexpected end of payload";
        return false;
    }
    const u8 raw_tag = payload[pos++];
    out = CommandView{};

    switch (static_cast<CommandOpKind>(raw_tag)) {
        case CommandOpKind::EmitNode:
            out.kind = CommandOpKind::EmitNode;
            if (!detail::read_uleb32_raw(payload, pos, out.node_id) ||
                !detail::read_str_raw(payload, pos, out.name) ||
                !detail::read_str_raw(payload, pos, out.type_name) ||
                !detail::read_str_raw(payload, pos, out.origin_path) ||
                !detail::read_str_raw(payload, pos, out.rule_id)) {
                if (err_cstr) *err_cstr = "truncated EmitNode command record";
                return false;
            }
            return true;

        case CommandOpKind::EmitEdge: {
            out.kind = CommandOpKind::EmitEdge;
            if (!detail::read_uleb32_raw(payload, pos, out.from_id) ||
                !detail::read_uleb32_raw(payload, pos, out.to_id) ||
                pos >= payload.size()) {
                if (err_cstr) *err_cstr = "truncated EmitEdge command record";
                return false;
            }
            const u8 ek = payload[pos++];
            if (!command_wire::valid_command_edge(ek)) {
                if (err_cstr) *err_cstr = "invalid EdgeKind in EmitEdge command record";
                return false;
            }
            out.edge_kind = static_cast<sema::EdgeKind>(ek);
            return true;
        }

        case CommandOpKind::SetParam:
            out.kind = CommandOpKind::SetParam;
            if (!detail::read_uleb32_raw(payload, pos, out.node_id) ||
                !detail::read_str_raw(payload, pos, out.name) ||
                !detail::read_str_raw(payload, pos, out.type_name)) {
                if (err_cstr) *err_cstr = "truncated SetParam command record";
                return false;
            }
            return true;

        case CommandOpKind::LowerOp: {
            out.kind = CommandOpKind::LowerOp;
            if (!detail::read_uleb32_raw(payload, pos, out.node_id) ||
                !detail::read_str_raw(payload, pos, out.name) ||
                !detail::read_uleb32_raw(payload, pos, out.param_count)) {
                if (err_cstr) *err_cstr = "truncated LowerOp command header";
                return false;
            }
            const size_t params_start = pos;
            for (u32 i = 0; i < out.param_count; ++i) {
                std::string_view k;
                std::string_view v;
                if (!detail::read_str_raw(payload, pos, k) ||
                    !detail::read_str_raw(payload, pos, v)) {
                    if (err_cstr) *err_cstr = "truncated LowerOp parameter pair";
                    return false;
                }
            }
            out.params_blob = payload.subspan(params_start, pos - params_start);
            return true;
        }

        case CommandOpKind::Diagnostic:
            out.kind = CommandOpKind::Diagnostic;
            if (!detail::read_str_raw(payload, pos, out.code) ||
                !detail::read_str_raw(payload, pos, out.rule_id) ||
                !detail::read_str_raw(payload, pos, out.origin_path) ||
                !detail::read_str_raw(payload, pos, out.message)) {
                if (err_cstr) *err_cstr = "truncated Diagnostic command record";
                return false;
            }
            return true;

        case CommandOpKind::StageMarker: {
            out.kind = CommandOpKind::StageMarker;
            if (pos >= payload.size()) {
                if (err_cstr) *err_cstr = "truncated StageMarker command record";
                return false;
            }
            const u8 st = payload[pos++];
            if (!command_wire::valid_command_stage(st)) {
                if (err_cstr) *err_cstr = "invalid Stage in StageMarker command record";
                return false;
            }
            out.stage = static_cast<Stage>(st);
            if (!detail::read_str_raw(payload, pos, out.name)) {
                if (err_cstr) *err_cstr = "truncated StageMarker label";
                return false;
            }
            return true;
        }
    }

    if (err_cstr) *err_cstr = "unknown CommandOpKind tag";
    return false;
}

}  // namespace

namespace detail {

bool read_uleb32_raw(std::span<const u8> buf, size_t& pos, u32& out) noexcept {
    u32 result = 0;
    unsigned shift = 0;
    for (int i = 0; i < 5; ++i) {
        if (pos >= buf.size()) return false;
        const u8 b = buf[pos++];
        if (i == 4 && (b & 0xF0u) != 0u) return false;  // u32 overflow or non-canonical 5th byte
        result |= static_cast<u32>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) {
            if (i > 0 && b == 0u) return false;  // reject non-canonical overlong encoding
            out = result;
            return true;
        }
        shift += 7u;
    }
    return false;
}

bool read_str_raw(std::span<const u8> buf, size_t& pos, std::string_view& out) noexcept {
    u32 len = 0;
    if (!read_uleb32_raw(buf, pos, len)) return false;
    if (len > buf.size() - pos) return false;
    out = std::string_view(reinterpret_cast<const char*>(buf.data() + pos), len);
    pos += len;
    return true;
}

}  // namespace detail

// ---------------------------------------------------------------------------
// CommandStreamView
// ---------------------------------------------------------------------------

bool CommandStreamView::is_command_stream(std::span<const u8> bytes) noexcept {
    return bytes.size() >= kCommandStreamHeaderBytes &&
           std::memcmp(bytes.data(), command_wire::kCommandMagic, 4) == 0;
}

bool CommandStreamView::open_verified(std::span<const u8> bytes,
                                      CommandStreamView& out,
                                      std::string* err_out) {
    out = CommandStreamView{};
    if (bytes.size() < kCommandStreamHeaderBytes) {
        if (err_out) *err_out = "command stream smaller than 16-byte header";
        return false;
    }
    if (std::memcmp(bytes.data(), command_wire::kCommandMagic, 4) != 0) {
        if (err_out) *err_out = "invalid command stream magic (expected VSLC)";
        return false;
    }
    const u16 version = read_u16_le(bytes.data() + 4);
    if (version != kCommandStreamVersion) {
        if (err_out) *err_out = "unsupported command stream version: " + std::to_string(version);
        return false;
    }
    const u16 flags = read_u16_le(bytes.data() + 6);
    if (flags != 0u) {
        if (err_out) *err_out = "unknown command stream header flags: " + std::to_string(flags);
        return false;
    }
    const u32 op_count = read_u32_le(bytes.data() + 8);
    const u32 payload_bytes = read_u32_le(bytes.data() + 12);
    if (static_cast<size_t>(payload_bytes) != bytes.size() - kCommandStreamHeaderBytes) {
        if (err_out) *err_out = "command stream payload_bytes does not match buffer size";
        return false;
    }

    const std::span<const u8> payload = bytes.subspan(kCommandStreamHeaderBytes);
    size_t pos = 0;
    CommandView scratch;
    const char* rec_err = nullptr;
    for (u32 i = 0; i < op_count; ++i) {
        if (!decode_one_record(payload, pos, scratch, err_out ? &rec_err : nullptr)) {
            if (err_out && rec_err) *err_out = rec_err;
            return false;
        }
    }
    if (pos != payload.size()) {
        if (err_out) *err_out = "command stream has trailing unconsumed bytes after op_count";
        return false;
    }

    out.bytes_ = bytes;
    out.version_ = version;
    out.flags_ = flags;
    out.op_count_ = op_count;
    out.verified_ = true;
    return true;
}

bool CommandStreamView::Cursor::next(CommandView& out) noexcept {
    if (remaining_ == 0u) return false;
    if (!decode_one_record(payload_, pos_, out, nullptr)) {
        remaining_ = 0u;
        return false;
    }
    --remaining_;
    return true;
}

}  // namespace vsl::rules
