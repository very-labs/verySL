#pragma once
#include "vsl/vsl_live_c.h"
#include "vsl/live/checkpoint.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

struct VslLiveSchema { vsl::compose::SharedSchema value; };
struct VslLiveChanges { vsl::compose::ChangeSet value; };
struct VslLivePublisher { vsl::live::Publisher value; };
struct VslLiveReplica { vsl::live::Replica value; vsl::compose::Scalar scratch{}; };
struct VslLivePacket { vsl::live::SharedPacket value; };
struct VslLiveResumeBatch { vsl::live::ResumeBatch value; };
struct VslLiveWriter { vsl::live::CheckpointWriter value; };
struct VslLiveReader { vsl::live::CheckpointReader value; };

namespace vsl::live_c {
static_assert(static_cast<u32>(live::SyncReason::ChunkConflict) == VSL_LIVE_CHUNK_CONFLICT);
static_assert(static_cast<u32>(live::Delivery::Resync) == VSL_LIVE_RESYNC);
static_assert(static_cast<u32>(live::Encoding::Adaptive) == VSL_LIVE_ADAPTIVE);
struct Failure { VslLiveStatus status; const char* message; };
VslLiveStatus diagnostic(VslLiveStatus code, const char* message) noexcept;
inline void require(bool ok, const char* msg = "invalid argument") {
    if (!ok) throw Failure{VSL_LIVE_INVALID_ARGUMENT, msg};
}
template<class F> VslLiveStatus guard(F&& f) noexcept {
    try {
        f();
        return diagnostic(VSL_LIVE_OK, "");
    } catch (const Failure& e) { return diagnostic(e.status, e.message); }
      catch (const std::bad_alloc&) { return diagnostic(VSL_LIVE_OUT_OF_MEMORY, "allocation failed"); }
      catch (const std::invalid_argument& e) { return diagnostic(VSL_LIVE_INVALID_ARGUMENT, e.what()); }
      catch (const std::out_of_range& e) { return diagnostic(VSL_LIVE_NOT_FOUND, e.what()); }
      catch (const std::length_error& e) { return diagnostic(VSL_LIVE_LIMIT, e.what()); }
      catch (const std::exception& e) { return diagnostic(VSL_LIVE_ERROR, e.what()); }
      catch (...) { return diagnostic(VSL_LIVE_ERROR, "unhandled C++ exception"); }
}
inline std::string_view view(VslLiveString s) {
    require(s.data || !s.size, "null string with nonzero length");
    return s.size ? std::string_view(s.data, s.size) : std::string_view{};
}
inline std::string str(VslLiveString s) { return std::string(view(s)); }
inline std::span<const u8> bytes(VslLiveBytes b) {
    require(b.data || !b.size, "null bytes with nonzero length");
    return {b.data,b.size};
}
inline compose::Scalar scalar(VslLiveScalar v) {
    switch (v.kind) {
    case VSL_LIVE_INT: return v.integer;
    case VSL_LIVE_FLOAT: return v.real;
    case VSL_LIVE_STRING: return str(v.text);
    default: throw std::invalid_argument("unknown scalar kind");
    }
}
inline VslLiveScalar scalar(const compose::Scalar& v) {
    if (auto i = std::get_if<i64>(&v)) return {VSL_LIVE_INT,*i,0,{}};
    if (auto d = std::get_if<double>(&v)) return {VSL_LIVE_FLOAT,0,*d,{}};
    const auto& s = std::get<std::string>(v);
    return {VSL_LIVE_STRING,0,0,{s.data(),s.size()}};
}
inline VslLiveAck ack(live::Ack a) noexcept { return {a.stream,a.epoch,a.revision,a.cursor,a.hash}; }
inline live::Ack ack(VslLiveAck a) noexcept { return {a.stream,a.epoch,a.revision,a.cursor,a.hash}; }
inline VslLiveReceiveResult result(live::ReceiveResult r) noexcept {
    return {static_cast<u32>(r.delivery),static_cast<u32>(r.reason),ack(r.current)};
}
template<class T> void copy_to(std::span<const T> src, T* dst, size_t capacity, size_t* required) {
    require(required && (dst || !capacity));
    *required = src.size();
    if (capacity < src.size()) throw Failure{VSL_LIVE_BUFFER_TOO_SMALL,"insufficient output capacity"};
    if (!src.empty()) std::copy(src.begin(),src.end(),dst);
}
}
