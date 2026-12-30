#include "vsl/ext/ue_asset/generated_class_codec.hpp"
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

constexpr i32 remove_ufield_next = 29, always_authoritative = 35, fproperties = 4;
constexpr u32 cooked = 0x200, filter_editor_only = 0x80000000;
constexpr u32 native_class = 0x80, intrinsic_class = 0x10000000, compiled_from_blueprint = 0x40000;
constexpr u32 class_default_object = 0x10;

bool supported(const CodecVersionContext& ctx) {
    const auto framework = ctx.custom_version("FrameworkObject");
    const auto core = ctx.custom_version("CoreObject");
    return ctx.package && ctx.ue4_ver >= 504 && ctx.ue4_ver <= 522 &&
           (!ctx.ue5_ver || (ctx.ue5_ver >= 1000 && ctx.ue5_ver <= 1018)) && !(ctx.flags & (cooked | filter_editor_only)) &&
           framework <= 37 && core <= fproperties && (core < fproperties || framework >= remove_ufield_next);
}

enum class Ref { Class, Function, Field, Struct, Enum, Blueprint };

bool matches(Ref kind, std::string_view type) {
    switch (kind) {
        case Ref::Class: return type == "Class" || type.ends_with("GeneratedClass");
        case Ref::Function: return type == "Function" || type == "DelegateFunction" || type == "SparseDelegateFunction";
        case Ref::Field: return type.ends_with("Property") || matches(Ref::Function, type) || matches(Ref::Class, type) ||
                                matches(Ref::Struct, type) || matches(Ref::Enum, type);
        case Ref::Struct: return type == "ScriptStruct" || type == "UserDefinedStruct";
        case Ref::Enum: return type == "Enum" || type == "UserDefinedEnum";
        case Ref::Blueprint: return type.ends_with("Blueprint");
    }
    return false;
}

struct Reader {
    std::span<const u8> bytes;
    size_t pos;
    const PackageData& pkg;
    std::string text = "{ ReadOnlyPartial = true";

    template<class T>
    bool take(T& n) {
        static_assert(std::endian::native == std::endian::little);
        if (sizeof(n) > bytes.size() - pos) return false;
        std::memcpy(&n, bytes.data() + pos, sizeof(n));
        pos += sizeof(n);
        return true;
    }

    bool boolean(std::string_view label) {
        u32 value;
        if (!take(value) || value > 1) return false;
        text += label;
        text += value ? "true" : "false";
        return true;
    }

    template<class Read>
    bool list(std::string_view label, size_t minimum, Read read) {
        i32 count;
        if (!take(count) || count < 0 || size_t(count) > (bytes.size() - pos) / minimum) return false;
        text += label;
        text += "[";
        for (i32 i = 0; i < count; ++i) {
            if (i) text += ", ";
            if (!read()) return false;
        }
        text += "]";
        return true;
    }

    bool name(std::string_view label, std::string* type = nullptr) {
        i32 index, number;
        if (!take(index) || index < 0 || size_t(index) >= pkg.names.size() || !take(number) || number < 0 ||
            (type && number)) return false;
        auto value = pkg.names[index];
        if (value.empty()) return false;
        if (number) value += "_" + std::to_string(number - 1);
        if (type) *type = value;
        text += label;
        text += escape_vsl_str(value);
        return true;
    }

    std::string_view class_name(i32 index) const {
        if (index < 0) {
            const auto i = size_t(-(index + 1));
            if (i < pkg.imports.size()) return pkg.imports[i].class_name;
        } else if (index > 0 && size_t(index) <= pkg.exports.size()) {
            const auto cls = pkg.exports[index - 1].class_index;
            if (!cls) return "Class";
            if (cls > 0 && size_t(cls) <= pkg.exports.size()) return pkg.exports[cls - 1].object_name;
            if (cls < 0 && size_t(-(cls + 1)) < pkg.imports.size()) return pkg.imports[-(cls + 1)].object_name;
        }
        return {};
    }

    bool ref(std::string_view label, Ref kind, bool nullable = true, const i32* expected = nullptr) {
        i32 index;
        if (!take(index) || (expected && index != *expected) ||
            (index ? !matches(kind, class_name(index)) : !nullable)) return false;
        text += label;
        text += std::to_string(index);
        return true;
    }

    bool metadata() {
        u32 flags, present;
        if (!take(flags) || !take(present) || present > 1) return false;
        text += ", FieldFlags = " + std::to_string(flags);
        return !present || list(", MetaData = ", 12, [&] {
            std::string value;
            if (!name("{ Key = ") || !read_binary_string(bytes, pos, value, [](const char*) { return false; })) return false;
            text += ", Value = " + escape_vsl_str(value) + " }";
            return true;
        });
    }

    bool property_type(std::string_view type, unsigned depth, bool underlying) {
        if (type == "ByteProperty") return ref(", Enum = ", Ref::Enum);
        if (type == "IntProperty" || type == "Int8Property" || type == "Int16Property" || type == "Int64Property" ||
            type == "UInt16Property" || type == "UInt32Property" || type == "UInt64Property") return true;
        if (underlying) return false;
        if (type == "BoolProperty") {
            u8 width, offset, mask, field_mask, size, native;
            if (!take(width) || !take(offset) || !take(mask) || !take(field_mask) || !take(size) || !take(native) ||
                offset >= width || native > 1) return false;
            text += ", FieldSize = " + std::to_string(width) + ", ByteOffset = " + std::to_string(offset) +
                    ", ByteMask = " + std::to_string(mask) + ", FieldMask = " + std::to_string(field_mask) +
                    ", BoolSize = " + std::to_string(size) + ", NativeBool = " + std::to_string(native);
            return true;
        }
        if (type == "StructProperty") return ref(", Struct = ", Ref::Struct);
        if (type == "InterfaceProperty") return ref(", InterfaceClass = ", Ref::Class);
        if (type == "DelegateProperty" || type == "MulticastInlineDelegateProperty" || type == "MulticastSparseDelegateProperty")
            return ref(", SignatureFunction = ", Ref::Function);
        if (type == "ObjectProperty" || type == "SoftObjectProperty" || type == "WeakObjectProperty" || type == "LazyObjectProperty")
            return ref(", PropertyClass = ", Ref::Class);
        if (type == "ClassProperty" || type == "SoftClassProperty")
            return ref(", PropertyClass = ", Ref::Class) && ref(", MetaClass = ", Ref::Class);
        if (type == "EnumProperty") return ref(", Enum = ", Ref::Enum) && field(", Underlying = ", depth + 1, true);
        if (type == "ArrayProperty" || type == "SetProperty") return field(", Inner = ", depth + 1);
        if (type == "MapProperty") return field(", Key = ", depth + 1) && field(", Value = ", depth + 1);
        return type == "FloatProperty" || type == "DoubleProperty" || type == "NameProperty" ||
               type == "StrProperty" || type == "TextProperty";
    }

    bool field(std::string_view label, unsigned depth, bool underlying = false) {
        if (depth >= 16) return false;
        const auto start = pos;
        text += label;
        text += "{ Offset = " + std::to_string(start);
        std::string type;
        i32 dim, size;
        u64 flags;
        std::uint16_t rep;
        u8 condition;
        if (!name(", Type = ", &type) || !name(", Name = ") || !metadata() || !take(dim) || dim <= 0 ||
            !take(size) || size < 0 || !take(flags) || !take(rep)) return false;
        text += ", ArrayDim = " + std::to_string(dim) + ", ElementSize = " + std::to_string(size) +
                ", PropertyFlags = \"" + std::to_string(flags) + "\", RepIndex = " + std::to_string(rep);
        if (!name(", RepNotifyFunc = ") || !take(condition)) return false;
        text += ", ReplicationCondition = " + std::to_string(condition);
        if (!property_type(type, depth, underlying)) return false;
        text += ", Size = " + std::to_string(pos - start) + " }";
        return true;
    }

    bool structure(const CodecVersionContext& ctx) {
        const bool legacy = ctx.custom_version("FrameworkObject") < remove_ufield_next;
        text += ", OffsetBase = \"NativePayload\"";
        if (legacy && !ref(", Next = ", Ref::Field)) return false;
        if (!ref(", SuperStruct = ", Ref::Class, false, ctx.current_export ? &ctx.current_export->super_index : nullptr)) return false;
        if (legacy) {
            if (!ref(", FirstChild = ", Ref::Field)) return false;
        } else if (!list(", Children = ", 4, [&] { return ref("", Ref::Field); })) return false;
        if (ctx.custom_version("CoreObject") >= fproperties && !list(", Fields = ", 51, [&] { return field("", 0); })) return false;
        i32 bytecode, storage;
        if (!take(bytecode) || !take(storage) || bytecode < 0 || storage < 0 || (!bytecode != !storage) ||
            size_t(storage) > bytes.size() - pos) return false;
        text += ", Script = { Offset = " + std::to_string(pos) + ", Size = " + std::to_string(storage) +
                ", BytecodeSize = " + std::to_string(bytecode) + " }";
        pos += size_t(storage);
        return true;
    }

    bool declaration(const CodecVersionContext& ctx) {
        if (!structure(ctx) || !list(", FuncMap = ", 12, [&] {
            if (!name("{ Name = ") || !ref(", Function = ", Ref::Function)) return false;
            text += " }";
            return true;
        })) return false;
        u32 flags;
        if (!take(flags) || !(flags & compiled_from_blueprint) || (flags & (native_class | intrinsic_class))) return false;
        text += ", ClassFlags = " + std::to_string(flags);
        if (!ref(", ClassWithin = ", Ref::Class, false) || !name(", ClassConfigName = ") ||
            !ref(", ClassGeneratedBy = ", Ref::Blueprint)) return false;
        if (!list(", Interfaces = ", 12, [&] {
            i32 offset;
            if (!ref("{ Class = ", Ref::Class, false) || !take(offset)) return false;
            text += ", PointerOffset = " + std::to_string(offset);
            if (!boolean(", ImplementedByK2 = ")) return false;
            text += " }";
            return true;
        })) return false;
        i32 cdo;
        if (!boolean(", DeprecatedForceScriptOrder = ") || !name(", Dummy = ") || !boolean(", Cooked = ") ||
            !take(cdo) || cdo <= 0 || size_t(cdo) > pkg.exports.size()) return false;
        const auto& object = pkg.exports[cdo - 1];
        if (!(object.object_flags & class_default_object) || object.class_index <= 0 ||
            !matches(Ref::Class, class_name(object.class_index)) ||
            (ctx.current_export && &pkg.exports[object.class_index - 1] != ctx.current_export)) return false;
        text += ", ClassDefaultObject = " + std::to_string(cdo);
        return true;
    }
};

CodecCustomHook read_only(bool generated) {
    CodecCustomHook hook;
    hook.decode_vsl = [generated](std::span<const u8> bytes, size_t& pos, const CodecVersionContext& ctx, std::string& text) {
        if (pos > bytes.size() || !supported(ctx)) return false;
        Reader reader{bytes, pos, *ctx.package};
        if (generated) {
            if (!reader.declaration(ctx)) return false;
        } else if (ctx.custom_version("FrameworkObject") >= always_authoritative ||
                   !reader.boolean(", LegacyGeneratedClassIsAuthoritative = ")) return false;
        if (reader.pos != bytes.size()) return false;
        reader.text += " }";
        text = std::move(reader.text);
        pos = reader.pos;
        return true;
    };
    return hook;
}

}

void register_generated_class_codecs(CodecRegistry& registry) {
    registry.register_custom_hook("ue.generated_class", read_only(true));
    registry.register_custom_hook("ue.blueprint_legacy", read_only(false));
}

}
