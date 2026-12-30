#include "../src/package/movie_channel.hpp"
#include "vsl/text/parser.hpp"

#include <cstddef>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::ext::ue_asset;
using field_detail::movie_channel;
using Bytes = std::vector<u8>;
constexpr std::string_view single = "MovieSceneFloatChannel";
constexpr std::string_view real64 = "MovieSceneDoubleChannel";
constexpr std::string_view range = "MovieSceneFrameRange";

void check(bool ok, std::string_view message) {
    if (!ok) throw std::runtime_error(std::string(message));
}

template<class T> void set(Bytes& data, size_t offset, T n) {
    std::memcpy(data.data() + offset, &n, sizeof(n));
}

PackageData fixture(i32 branch = 53, i32 seq = 13) {
    PackageData pkg;
    auto& versions = pkg.summary.custom_versions;
    if (seq >= 0) versions.push_back({resolve_custom_version_key("SequencerObject"), seq, "SequencerObject"});
    if (branch >= 0) versions.push_back({resolve_custom_version_key("FortniteMainBranch"), branch, "FortniteMainBranch"});
    return pkg;
}

std::string decode(const PackageData& pkg, std::string_view type, const Bytes& bytes, bool ok = true) {
    size_t pos = 0;
    std::string text = "X = ";
    Bytes encoded;
    check(movie_channel(pkg, type, bytes, pos, nullptr, 0, text, encoded) == ok, type);
    check(encoded.empty() && pos == (ok ? bytes.size() : 0) && (ok || text == "X = "), "decode boundary");
    return text;
}

Bytes encode(const PackageData& pkg, std::string_view type, const Bytes& bytes, std::string text, bool ok = true) {
    auto parsed = text::parse_text(text + "\n");
    const auto& m = parsed.model;
    check(!parsed.diags.has_errors() && m.root_entries.size() == 1, text);
    Bytes out{42};
    size_t pos = 0;
    check(movie_channel(pkg, type, bytes, pos, &m, m.value_of_entry(m.root_entries.front()), text, out) == ok, text);
    check(pos == (ok ? bytes.size() : 0) && out.size() == pos + 1 && out.front() == 42, "encode boundary");
    return {out.begin() + 1, out.end()};
}

std::string edit(std::string text, std::string_view from, std::string_view to) {
    return text.replace(text.find(from), from.size(), to);
}

void verify(const PackageData& pkg, std::string_view type, const Bytes& bytes, const Bytes& expected,
            std::string_view from, std::string_view to) {
    const auto original = decode(pkg, type, bytes);
    check(encode(pkg, type, bytes, original) == bytes, "no-op");
    const auto edited = edit(original, from, to);
    const auto result = encode(pkg, type, bytes, edited);
    check(result == expected && decode(pkg, type, result) == edited, "exact edit and re-read");
    check(encode(pkg, type, result, original) == bytes, "restore");
    for (size_t i = 0; i < bytes.size(); ++i) {
        Bytes truncated(bytes.begin(), bytes.begin() + i);
        decode(pkg, type, truncated, false);
        encode(pkg, type, truncated, original, false);
    }
}

void frames() {
    const PackageData pkg;
    Bytes data{1, 0, 0, 0, 0, 0, 8, 0, 0, 0};
    auto expected = data;
    set(expected, 1, i32(-3));
    verify(pkg, range, data, expected, "LowerValue = 0", "LowerValue = -3");
    auto text = decode(pkg, range, data);
    encode(pkg, range, data, edit(text, "LowerValue = 0", "LowerValue = 9"), false);
    auto upper = data;
    upper[5] = 1;
    verify(pkg, range, data, upper, "UpperType = 0", "UpperType = 1");
    encode(pkg, range, data, edit(text, "UpperType = 0", "UpperType = 3"), false);
    encode(pkg, range, data, edit(text, "UpperValue = 8", "UpperValue = 2147483648"), false);
    data[5] = 2;
    upper = data;
    upper[6] = 9;
    verify(pkg, range, data, upper, "UpperValue = 8", "UpperValue = 9");
    data[5] = 3;
    decode(pkg, range, data, false);
    data[5] = 0;
    data[1] = 9;
    decode(pkg, range, data, false);
    encode(pkg, range, data, decode(pkg, range, expected), false);
}

template<class T> void keys(std::string_view type) {
    auto pkg = fixture();
    constexpr size_t stride = sizeof(T) + 24;
    constexpr size_t first = 26, tangent = first + sizeof(T), def = first + stride * 2, flags = def + sizeof(T);
    Bytes data(flags + 16);
    data[0] = data[1] = 4;
    data[2] = 4;
    data[6] = data[22] = 2;
    set(data, 10, i32(-100));
    data[14] = 12;
    data[18] = stride;
    set(data, first, T(1.25));
    set(data, first + stride, T(-3.5));
    set(data, tangent, -0.5f);
    data[tangent + 16] = 3;
    data[tangent + 17] = 77;
    data[tangent + 20] = 2;
    data[tangent + 21] = 4;
    data[tangent + 23] = 85;
    set(data, def, T(-0.0));
    data[flags] = data[flags + 8] = 1;
    set(data, flags + 4, i32(60000));
    auto expected = data;
    set(expected, first, T(2.5));
    verify(pkg, type, data, expected, "Value = 1.25", "Value = 2.5");
    if (type == real64) {
        expected = data;
        set(expected, first, 1.0000000000000002);
        verify(pkg, type, data, expected, "Value = 1.25", "Value = 1.0000000000000002");
    }
    const auto text = decode(pkg, type, data);
    check(text.find("InterpMode = 2, TangentMode = 4") != text.npos, "bulk padding");
    auto reject = [&](std::string_view from, std::string_view to) {
        encode(pkg, type, data, edit(text, from, to), false);
    };
    reject("Keys", "Other");
    expected = data;
    set(expected, def, T(-2.25));
    verify(pkg, type, data, expected, "DefaultValue = \"-0.0\"", "DefaultValue = -2.25");
    check(encode(pkg, type, data, edit(text, "DefaultValue = \"-0.0\"", "DefaultValue = 0.0")) == data, "legacy zero");
    reject("DefaultValue = \"-0.0\"", "DefaultValue = \"0.0\"");
    auto change = [&](size_t at, auto value, std::string_view from, std::string_view to) {
        auto copy = data;
        set(copy, at, value);
        verify(pkg, type, data, copy, from, to);
    };
    change(10, i32(-99), "Frame = -100", "Frame = -99");
    change(flags + 12, i32(1), "ShowCurve = false", "ShowCurve = true");
    change(tangent, -0.25f, "ArriveTangent = -0.5", "ArriveTangent = -0.25");
    change(tangent + 20, u8(1), "InterpMode = 2", "InterpMode = 1");
    change(flags + 8, i32(1001), "TickDenominator = 1", "TickDenominator = 1001");
    reject("Frame = -100", "Frame = 12");
    reject("InterpMode = 2", "InterpMode = 4");
    reject("TangentMode = 4", "TangentMode = -1");
    reject("TickDenominator = 1", "TickDenominator = 0");
    reject("ShowCurve = false", "ShowCurve = 1");
    reject("1.25", "9007199254740993");
    if (type == single) reject("1.25", "16777217");
    auto bad = [&](size_t at, auto value) {
        auto copy = data;
        set(copy, at, value);
        decode(pkg, type, copy, false);
        encode(pkg, type, copy, text, false);
    };
    bad(0, u8(6));
    bad(2, i32(8));
    bad(6, i32(-1));
    bad(6, i32(65537));
    bad(14, i32(-101));
    bad(18, i32(24));
    bad(22, i32(1));
    bad(first, std::numeric_limits<T>::quiet_NaN());
    bad(tangent, std::numeric_limits<float>::infinity());
    bad(tangent + 16, u8(4));
    bad(tangent + 20, u8(4));
    bad(tangent + 21, u8(5));
    bad(flags, i32(2));
    bad(flags + 8, i32(0));
    bad(flags + 12, i32(-1));
    decode(fixture(53, -1), type, data, false);
    decode(fixture(52, 11), type, data, false);
    decode(fixture(53, 14), type, data, false);
    decode(fixture(269), type, data, false);
    if (type == real64) {
        pkg.summary.ue5_version = 1003;
        decode(pkg, type, data, false);
    }
}

void empty_channel() {
    auto pkg = fixture(-1, 12);
    Bytes data(34);
    data[2] = 4;
    data[10] = 28;
    data[22] = data[30] = 1;
    set(data, 26, i32(24000));
    auto expected = data;
    set(expected, 18, 4.5f);
    verify(pkg, single, data, expected, "DefaultValue = 0.0", "DefaultValue = 4.5");
    decode(fixture(52), single, data);
    decode(fixture(53), single, data, false);
    decode(pkg, "Other", data, false);
    data[22] = 0;
    const auto text = decode(pkg, single, data);
    expected[22] = 0;
    verify(pkg, single, data, expected, "DefaultValue = 0.0", "DefaultValue = 4.5");
    Bytes bounded{9};
    bounded.insert(bounded.end(), data.begin(), data.end());
    bounded.push_back(7);
    size_t pos = 1;
    std::string result = "X = ";
    Bytes out;
    check(movie_channel(pkg, single, bounded, pos, nullptr, 0, result, out) && result == text && pos == 35, "bounded input");
}
}

int main() try {
    frames();
    keys<float>(single);
    keys<double>(real64);
    empty_channel();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
