#include "movie_channel.hpp"

#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {
namespace {

using Bytes = std::span<const u8>;

template<class T> T load(Bytes data, size_t offset) {
    T value;
    std::memcpy(&value, data.data() + offset, sizeof(T));
    return value;
}

struct Projection {
    const Model* model;
    std::string text;
    std::vector<u8> data;

    bool begin(u32 id, size_t count, bool list = false) {
        if (!model) { text += list ? "[" : "{ "; return true; }
        if (!id || id >= model->values.size()) return false;
        const auto& v = model->values[id];
        if (v.kind != ValueKind::Container || !v.payload || v.payload >= model->containers.size()) return false;
        const auto& c = model->containers[v.payload];
        return c.kind == (list ? ContainerKind::Bracket : ContainerKind::Brace) && c.entries_cnt == count &&
               model->container_entries(static_cast<u32>(v.payload)).size() == count;
    }

    bool child(u32 parent, size_t i, std::string_view name, u32& id) {
        if (!model) {
            if (i) text += ", ";
            if (!name.empty()) { text += name; text += " = "; }
            id = 0;
            return true;
        }
        const auto entries = model->container_entries(static_cast<u32>(model->values[parent].payload));
        if (i >= entries.size() || !entries[i] || entries[i] >= model->entries.size()) return false;
        const auto& e = model->entries[entries[i]];
        if (e.params || e.mounts_cnt || e.typeargs_cnt || !e.tail || e.tail >= model->tails.size()) return false;
        if (name.empty() ? e.head != 0 : (!e.head || e.head >= model->refs.size() || model->format_ref(e.head) != name)) return false;
        const auto& t = model->tails[e.tail];
        id = t.a;
        return t.kind == (name.empty() ? TailKind::Bare : TailKind::Bind) && id && id < model->values.size();
    }

    bool integer(u32 parent, size_t i, std::string_view name, size_t offset, u8 maximum = 0) {
        const i32 original = maximum ? data[offset] : load<i32>(data, offset);
        if (maximum && original > maximum) return false;
        u32 id;
        if (!child(parent, i, name, id)) return false;
        if (!model) { text += std::to_string(original); return true; }
        const auto& v = model->values[id];
        if (v.kind != ValueKind::Int) return false;
        const auto n = std::bit_cast<i64>(v.payload);
        if (maximum) {
            if (n < 0 || n > maximum) return false;
            data[offset] = static_cast<u8>(n);
            return true;
        }
        if (n < std::numeric_limits<i32>::min() || n > std::numeric_limits<i32>::max()) return false;
        const i32 value = static_cast<i32>(n);
        std::memcpy(data.data() + offset, &value, sizeof(value));
        return true;
    }

    bool flag(u32 parent, size_t i, std::string_view name, size_t offset) {
        const auto value = load<i32>(data, offset);
        u32 id;
        if ((value != 0 && value != 1) || !child(parent, i, name, id)) return false;
        const auto literal = value ? "true" : "false";
        if (!model) { text += literal; return true; }
        const auto& v = model->values[id];
        if (v.kind != ValueKind::Ref || !v.payload || v.payload >= model->refs.size()) return false;
        const auto ref = model->format_ref(static_cast<u32>(v.payload));
        if (ref != "true" && ref != "false") return false;
        const i32 next = ref == "true";
        std::memcpy(data.data() + offset, &next, sizeof(next));
        return true;
    }

    template<class T> bool real(u32 parent, size_t i, std::string_view name, size_t offset) {
        u32 id;
        const T original = load<T>(data, offset);
        if (!std::isfinite(original) || !child(parent, i, name, id)) return false;
        if (!model) {
            if (original == 0 && std::signbit(original)) { text += "\"-0.0\""; return true; }
            char buf[64];
            const auto r = std::to_chars(buf, buf + sizeof(buf), double(original), std::chars_format::general);
            if (r.ec != std::errc{}) return false;
            const std::string_view literal(buf, r.ptr - buf);
            text += literal;
            if (literal.find_first_of(".eE") == literal.npos) text += ".0";
            return true;
        }
        const auto& v = model->values[id];
        const bool negative_zero = v.kind == ValueKind::String && v.payload < model->strings.size() &&
                                   model->str(static_cast<u32>(v.payload)) == "-0.0";
        if (!negative_zero && v.kind != ValueKind::Float && v.kind != ValueKind::Int) return false;
        const auto n = std::bit_cast<i64>(v.payload);
        const double number = negative_zero ? -0.0 : v.kind == ValueKind::Float ? std::bit_cast<double>(v.payload) : double(n);
        if (!std::isfinite(number) || std::abs(number) > std::numeric_limits<T>::max()) return false;
        if (v.kind == ValueKind::Int && (number >= 0x1p63 || static_cast<i64>(number) != n)) return false;
        if (number == original && (!negative_zero || std::signbit(original))) return true;
        const T value = static_cast<T>(number);
        if (double(value) != number) return false;
        std::memcpy(data.data() + offset, &value, sizeof(value));
        return true;
    }

    bool ordered_range() const {
        return data[0] == 2 || data[5] == 2 || load<i32>(data, 1) <= load<i32>(data, 6);
    }

    bool range(u32 id) {
        if (!ordered_range() || !begin(id, 4) || !integer(id, 0, "LowerType", 0, 2) ||
            !integer(id, 1, "LowerValue", 1) || !integer(id, 2, "UpperType", 5, 2) ||
            !integer(id, 3, "UpperValue", 6)) return false;
        if (!model) text += " }";
        return ordered_range();
    }

    template<class T> bool key(u32 id, size_t time, size_t value) {
        const size_t tangent = value + sizeof(T);
        if (!begin(id, 9) || !integer(id, 0, "Frame", time) || !real<T>(id, 1, "Value", value) ||
            !real<float>(id, 2, "ArriveTangent", tangent) || !real<float>(id, 3, "LeaveTangent", tangent + 4) ||
            !real<float>(id, 4, "ArriveTangentWeight", tangent + 8) || !real<float>(id, 5, "LeaveTangentWeight", tangent + 12) ||
            !integer(id, 6, "TangentWeightMode", tangent + 16, 3) || !integer(id, 7, "InterpMode", tangent + 20, 3) ||
            !integer(id, 8, "TangentMode", tangent + 21, 4)) return false;
        if (!model) text += " }";
        return true;
    }

    template<class T> bool channel(Bytes bytes, u32 id, bool show) {
        constexpr size_t stride = sizeof(T) + 24;
        if (bytes.size() < 10 || bytes[0] > 5 || bytes[1] > 5 || load<i32>(bytes, 2) != 4) return false;
        const auto count = load<i32>(bytes, 6);
        if (count < 0 || count > 65536) return false;
        const size_t values = 18 + size_t(count) * 4;
        const size_t def = values + size_t(count) * stride;
        const size_t flags = def + sizeof(T);
        const size_t size = flags + (show ? 16 : 12);
        if (bytes.size() < size || load<u32>(bytes, values - 8) != stride || load<i32>(bytes, values - 4) != count) return false;
        data.assign(bytes.begin(), bytes.begin() + size);
        u32 list;
        if (!begin(id, show ? 8 : 7) || !integer(id, 0, "PreInfinityExtrap", 0, 5) ||
            !integer(id, 1, "PostInfinityExtrap", 1, 5) || !child(id, 2, "Keys", list) || !begin(list, count, true)) return false;
        for (size_t i = 0; i < size_t(count); ++i) {
            const auto time = 10 + i * 4;
            u32 item;
            if ((i && load<i32>(bytes, time) <= load<i32>(bytes, time - 4)) ||
                !child(list, i, {}, item) || !key<T>(item, time, values + i * stride) ||
                (i && load<i32>(data, time) <= load<i32>(data, time - 4))) return false;
        }
        if (!model) text += "]";
        if (load<i32>(bytes, flags + 4) <= 0 || load<i32>(bytes, flags + 8) <= 0 || !real<T>(id, 3, "DefaultValue", def) ||
            !flag(id, 4, "HasDefaultValue", flags) || !integer(id, 5, "TickNumerator", flags + 4) ||
            !integer(id, 6, "TickDenominator", flags + 8) || (show && !flag(id, 7, "ShowCurve", flags + 12)) ||
            load<i32>(data, flags + 4) <= 0 || load<i32>(data, flags + 8) <= 0) return false;
        if (!model) text += " }";
        return true;
    }
};

}

bool is_movie_channel(std::string_view name) {
    return name == "MovieSceneFloatChannel" || name == "MovieSceneDoubleChannel" || name == "MovieSceneFrameRange";
}

bool movie_channel(const PackageData& pkg, std::string_view name, Bytes bytes, size_t& pos,
                   const Model* model, u32 value_id, std::string& text, std::vector<u8>& encoded) {
    if (!is_movie_channel(name) || pos > bytes.size()) return false;
    bytes = bytes.subspan(pos);
    Projection view{model, {}, {}};
    if (name == "MovieSceneFrameRange") {
        if (bytes.size() < 10) return false;
        view.data.assign(bytes.begin(), bytes.begin() + 10);
        if (!view.range(value_id)) return false;
    } else {
        const auto sequencer = pkg.summary.find_custom_version("SequencerObject");
        const auto branch = pkg.summary.find_custom_version("FortniteMainBranch");
        if (sequencer < 12 || sequencer > 13 || branch < -1 || branch > 268) return false;
        if (name == "MovieSceneDoubleChannel") {
            if (pkg.summary.ue5_version < 1004 || !view.channel<double>(bytes, value_id, branch >= 53)) return false;
        } else if (!view.channel<float>(bytes, value_id, branch >= 53)) return false;
    }
    if (model) encoded.insert(encoded.end(), view.data.begin(), view.data.end());
    else text += view.text;
    pos += view.data.size();
    return true;
}

}
