#include "vsl/ext/ue_asset/function_codec.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "../binary_string.hpp"
#include "../vsl_string.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace vsl::ext::ue_asset {
namespace {

constexpr i32 remove_ufield_next = 29;
constexpr i32 fproperties = 4;
constexpr i32 event_graph_fastcalls = 451;
constexpr u32 net_function = 0x40;
constexpr u32 cooked = 0x200;
constexpr u32 filter_editor_only = 0x80000000;

enum class Target { Field, Function, Class, Struct, Enum };

bool integer_type(std::string_view type) {
    return type == "ByteProperty" || type == "IntProperty" || type == "Int8Property" || type == "Int16Property" ||
           type == "Int64Property" || type == "UInt16Property" || type == "UInt32Property" || type == "UInt64Property";
}

bool matches(Target target, std::string_view type) {
    switch (target) {
        case Target::Function: return type == "Function" || type == "DelegateFunction" || type == "SparseDelegateFunction";
        case Target::Class: return type == "Class" || type.ends_with("GeneratedClass");
        case Target::Struct: return type == "ScriptStruct" || type == "UserDefinedStruct";
        case Target::Enum: return type == "Enum" || type == "UserDefinedEnum";
        case Target::Field: return type.ends_with("Property") || matches(Target::Function, type) ||
                                   matches(Target::Class, type) || matches(Target::Struct, type) || matches(Target::Enum, type);
    }
    return false;
}

struct DeclarationReader {
    std::span<const u8> bytes;
    const CodecVersionContext& ctx;
    std::string& text;
    size_t pos;

    template<class T>
    bool take(T& value) {
        static_assert(std::endian::native == std::endian::little);
        if (sizeof(T) > bytes.size() - pos) return false;
        std::memcpy(&value, bytes.data() + pos, sizeof(T));
        pos += sizeof(T);
        return true;
    }

    bool count(i32& n, size_t minimum) {
        return take(n) && n >= 0 && size_t(n) <= (bytes.size() - pos) / minimum;
    }

    bool valid_reference(i32 index, Target target) const {
        const auto& pkg = *ctx.package;
        if (!index) return true;
        if (index < 0) {
            const auto i = size_t(-(index + 1));
            return i < pkg.imports.size() && matches(target, pkg.imports[i].class_name);
        }
        if (size_t(index) > pkg.exports.size()) return false;
        const auto cls = pkg.exports[index - 1].class_index;
        if (!cls) return matches(target, "Class");
        if (cls > 0) return size_t(cls) <= pkg.exports.size() && matches(target, pkg.exports[cls - 1].object_name);
        const auto i = size_t(-(cls + 1));
        return i < pkg.imports.size() && matches(target, pkg.imports[i].object_name);
    }

    bool reference(std::string_view label, Target target) {
        i32 index;
        if (!take(index) || !valid_reference(index, target)) return false;
        text += label;
        text += std::to_string(index);
        return true;
    }

    bool name(std::string& value, bool type = false) {
        i32 index, number;
        if (!take(index) || index < 0 || size_t(index) >= ctx.package->names.size() ||
            !take(number) || number < 0 || (type && number)) return false;
        value = ctx.package->names[index];
        if (number) value += "_" + std::to_string(number - 1);
        return !value.empty();
    }

    bool metadata() {
        if (!(ctx.flags & filter_editor_only)) {
            u32 flags;
            if (!take(flags)) return false;
            text += ", FieldFlags = " + std::to_string(flags);
        }
        if (ctx.flags & cooked) return true;
        i32 present, n;
        if (!take(present)) return false;
        if (!present) return true;
        if (present != 1 || !count(n, 12)) return false;
        text += ", MetaData = [";
        for (i32 i = 0; i < n; ++i) {
            std::string key, value;
            if (!name(key) || !read_binary_string(bytes, pos, value, [](const char*) { return false; })) return false;
            if (i) text += ", ";
            text += "{ Key = " + escape_vsl_str(key) + ", Value = " + escape_vsl_str(value) + " }";
        }
        text += "]";
        return true;
    }

    bool property_type(std::string_view type, unsigned depth) {
        if (type == "BoolProperty") {
            u8 field_size, offset, byte_mask, field_mask, size, native;
            if (!take(field_size) || !take(offset) || !take(byte_mask) || !take(field_mask) ||
                !take(size) || !take(native) || native > 1 || offset >= field_size) return false;
            text += ", FieldSize = " + std::to_string(field_size) + ", ByteOffset = " + std::to_string(offset) +
                    ", ByteMask = " + std::to_string(byte_mask) + ", FieldMask = " + std::to_string(field_mask) +
                    ", BoolSize = " + std::to_string(size) + ", NativeBool = " + std::to_string(native);
            return true;
        }
        if (type == "StructProperty") return reference(", Struct = ", Target::Struct);
        if (type == "InterfaceProperty") return reference(", InterfaceClass = ", Target::Class);
        if (type == "DelegateProperty" || type == "MulticastInlineDelegateProperty" ||
            type == "MulticastSparseDelegateProperty") return reference(", SignatureFunction = ", Target::Function);
        if (type == "ObjectProperty" || type == "SoftObjectProperty" || type == "WeakObjectProperty" ||
            type == "LazyObjectProperty") return reference(", PropertyClass = ", Target::Class);
        if (type == "ClassProperty" || type == "SoftClassProperty")
            return reference(", PropertyClass = ", Target::Class) && reference(", MetaClass = ", Target::Class);
        if (type == "ByteProperty") return reference(", Enum = ", Target::Enum);
        if (type == "EnumProperty") return reference(", Enum = ", Target::Enum) && field(", Underlying = ", depth + 1, true);
        if (type == "ArrayProperty" || type == "SetProperty" || type == "OptionalProperty")
            return field(", Inner = ", depth + 1);
        if (type == "MapProperty") return field(", Key = ", depth + 1) && field(", Value = ", depth + 1);
        return integer_type(type) || type == "FloatProperty" || type == "DoubleProperty" ||
               type == "NameProperty" || type == "StrProperty" || type == "TextProperty";
    }

    bool field(std::string_view label, unsigned depth, bool enum_underlying = false) {
        const auto start = pos;
        std::string type, identifier, notify;
        if (depth >= 16 || !name(type, true) || !name(identifier)) return false;
        if (enum_underlying && !integer_type(type)) return false;
        text += label;
        text += "{ Offset = " + std::to_string(start) + ", Type = " + escape_vsl_str(type) +
                ", Name = " + escape_vsl_str(identifier);
        i32 dim, size;
        u64 flags;
        std::uint16_t rep_index;
        u8 condition;
        if (!metadata() || !take(dim) || dim <= 0 || !take(size) || size < 0 || !take(flags) ||
            !take(rep_index) || !name(notify) || !take(condition)) return false;
        text += ", ArrayDim = " + std::to_string(dim) + ", ElementSize = " + std::to_string(size) +
                ", PropertyFlags = \"" + std::to_string(flags) + "\", RepIndex = " + std::to_string(rep_index) +
                ", RepNotifyFunc = " + escape_vsl_str(notify) + ", ReplicationCondition = " + std::to_string(condition);
        if (!depth) {
            constexpr u64 parameter = 0x80, out = 0x100, result = 0x400;
            text += !(flags & parameter) ? ", Role = .Local" : (flags & result) ? ", Role = .Return" :
                    (flags & out) ? ", Role = .OutParameter" : ", Role = .Parameter";
        }
        if (!property_type(type, depth)) return false;
        text += ", Size = " + std::to_string(pos - start) + " }";
        return true;
    }

    bool declaration() {
        const bool legacy = ctx.custom_version("FrameworkObject") < remove_ufield_next;
        text = "{ ReadOnlyPartial = true, OffsetBase = \"NativePayload\"";
        if (legacy && !reference(", Next = ", Target::Field)) return false;
        if (!reference(", SuperStruct = ", Target::Function)) return false;
        i32 n;
        if (legacy) {
            if (!reference(", FirstChild = ", Target::Field)) return false;
        } else {
            if (!count(n, 4)) return false;
            text += ", Children = [";
            for (i32 i = 0; i < n; ++i) if (!reference(i ? ", " : "", Target::Field)) return false;
            text += "]";
        }
        if (ctx.custom_version("CoreObject") >= fproperties) {
            if (!count(n, 43)) return false;
            text += ", Fields = [";
            for (i32 i = 0; i < n; ++i) if (!field(i ? ", " : "", 0)) return false;
            text += "]";
        }
        i32 bytecode, storage;
        if (!take(bytecode) || bytecode < 0 || !count(storage, 1) || (!storage != !bytecode)) return false;
        text += ", Script = { Offset = " + std::to_string(pos) + ", Size = " + std::to_string(storage) +
                ", BytecodeSize = " + std::to_string(bytecode) + " }";
        pos += size_t(storage);
        u32 flags;
        if (!take(flags)) return false;
        text += ", FunctionFlags = " + std::to_string(flags);
        if (flags & net_function) {
            std::int16_t offset;
            if (!take(offset)) return false;
            text += ", RepOffset = " + std::to_string(offset);
        }
        if (ctx.ue4_ver >= event_graph_fastcalls) {
            i32 call;
            if (!reference(", EventGraphFunction = ", Target::Function) || !take(call)) return false;
            text += ", EventGraphCallOffset = " + std::to_string(call);
        }
        text += " }";
        return pos == bytes.size();
    }
};

}

void register_function_codecs(CodecRegistry& registry) {
    CodecCustomHook hook;
    hook.decode_vsl = [](std::span<const u8> bytes, size_t& pos, const CodecVersionContext& ctx, std::string& text) {
        if (!ctx.package || pos > bytes.size() || ctx.ue4_ver < 214) return false;
        DeclarationReader reader{bytes, ctx, text, pos};
        if (!reader.declaration()) return false;
        pos = reader.pos;
        return true;
    };
    registry.register_custom_hook("ue.function_declaration", std::move(hook));
}

}
