#pragma once

#include "vsl/model/arena.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::json {

/// Minimal JSON value. Object keys keep insertion order so serialization is
/// deterministic and diff-friendly.
struct Value;
using Array = std::vector<Value>;
using Object = std::vector<std::pair<std::string, Value>>;

struct Value {
    enum class Kind : u8 { Null, Bool, Int, UInt, Float, String, Array, Object };

    Kind kind = Kind::Null;
    bool b = false;
    i64 i = 0;
    u64 u = 0;
    double f = 0.0;
    std::string s;
    Array a;
    Object o;

    static Value null() { return Value{}; }
    static Value boolean(bool v) { Value x; x.kind = Kind::Bool; x.b = v; return x; }
    static Value integer(i64 v) { Value x; x.kind = Kind::Int; x.i = v; return x; }
    static Value uinteger(u64 v) { Value x; x.kind = Kind::UInt; x.u = v; return x; }
    static Value number(double v) { Value x; x.kind = Kind::Float; x.f = v; return x; }
    static Value string(std::string v) { Value x; x.kind = Kind::String; x.s = std::move(v); return x; }
    static Value array(Array v = {}) { Value x; x.kind = Kind::Array; x.a = std::move(v); return x; }
    static Value object(Object v = {}) { Value x; x.kind = Kind::Object; x.o = std::move(v); return x; }

    const Value* get(std::string_view key) const;
    void set(std::string key, Value v);
};

/// Serialize. `indent < 0` emits compact output.
std::string dump(const Value& v, int indent = -1);

/// Parse. Returns false and fills `err` on malformed input.
bool parse(std::string_view text, Value& out, std::string& err);

}  // namespace vsl::json
