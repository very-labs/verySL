#pragma once
#include "vsl/wire/model_view.hpp"
#include "vsl/model/columnar.hpp"
#include <variant>

namespace vsl::wire {

enum class LayoutKind { Compact, Native, SoA, AoSoA };
struct FieldSpec { std::string name; ColumnType type; };
using Scalar = std::variant<i64, double, bool>;

class LayoutPlan {
public:
    struct Field {
        FieldSpec spec;
        size_t offset = 0;
        std::optional<Scalar> constant;
    };
    u32 rows() const { return rows_; }
    size_t stride() const { return stride_; }
    size_t size_bytes() const { return bytes_; }
    std::span<const Field> fields() const { return fields_; }
    Scalar read(std::span<const u8> bytes, u32 row, size_t field) const;
private:
    friend class ScalarTable;
    size_t address(u32 row, const Field& field) const;
    std::vector<Field> fields_;
    LayoutKind kind_ = LayoutKind::Compact;
    size_t stride_ = 0, bytes_ = 0;
    u32 rows_ = 0, lanes_ = 1;
};

class ScalarTable {
public:
    static ScalarTable compile(const ModelView& view, u32 parent, std::span<const FieldSpec> schema,
                               LayoutKind kind, u32 lanes = 8);
    const LayoutPlan& plan() const { return plan_; }
    std::span<const u8> bytes() const;
    Scalar at(u32 row, size_t field) const { return plan_.read(bytes(), row, field); }
private:
    LayoutPlan plan_;
    std::variant<std::vector<u8>, PackedSoaTable, PackedAoSoaTable> data_;
};

} // namespace vsl::wire
