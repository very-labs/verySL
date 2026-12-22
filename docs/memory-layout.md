# 编辑模型、只读视图和数值布局

## 复测

```sh
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DVSL_BUILD_TESTS=ON
cmake --build build-release --target bench_memory bench_vsl test_storage test_layout
ctest --test-dir build-release -R 'vsl_(storage|layout)' --output-on-failure
build-release/bench_memory
build-release/bench_vsl
```

固定输入包含 10,000 个根，每个根有 9 个整数字段，共 100,000 个 Entry，文本为 2,478,904 字节。macOS arm64 上通过 `malloc_zone_statistics` 记录操作前后 `size_in_use` 之差。输入和生成器在解析前已存在。模型保留的源码副本计入解析结果。数据反映操作返回后的活跃堆增量，无法据此推断峰值、RSS 或调用过程中临时分配次数。其他平台输出数组容量和有效载荷。数组容量不计分配器舍入和外部对象。

| 项目（字节） | 原实现 | 优化后 |
| --- | ---: | ---: |
| 解析后编辑模型堆增量 | 52,958,672 | 26,116,144 |
| 位置表容量 | 16,777,216 | 2,550,024 |
| 含 HASH 的 VSLB | 23,179,440 | 23,179,440 |
| 已有缓冲区上 `VslbView::open` 的堆增量 | 0 | 0 |
| 完整解码堆增量 | 20,076,000 | 19,185,728 |

这个样本的解析后活跃堆减少 50.69%。位置分布、重复字符串比例、分配器和容器增长策略都会影响结果。解析会预估容量，并在较大文档上压缩和收紧数组，额外处理会消耗时间。用 `bench_vsl` 单独对比解析耗时、散列和增量往返。

## 编辑与迁移

`Model::trim_storage()` 保留现有 ID、独立记录、源码和位置，也保留已脱离根的记录。需要清除不可达记录时使用 `compact()`。大文档解析后自动调用 `trim_storage()`。

公开 C++ 成员 `strings` 和 `spans` 从标准向量换成专用表。重新编译 C++ 调用方，依赖向量类型或迭代器的代码改用 `size()` 和下标。用 `intern_string()` 写入，用 `str(id)` 读取带长度的字节串。字符串总字节数受 32 位偏移限制。追加字符串或收紧存储后重新取得字符串视图。C 接口和 VSLB 编码保持原格式。

每 64 条位置共用一个基准。偏移差、行差和长度分别用 12、7 和 12 位，跨文件或超范围记录使用完整位置。通过 `const Model&` 读取位置会按值返回。非 const 下标和可写迭代会展开整张位置表，批量编辑后可再次压缩。压缩、扩容和展开都会使原来的引用失效。

## 统一读取

链接 `vsl_wire`，包含 `vsl/wire/model_view.hpp`。下例的 `model` 是仍然存活的 `vsl::Model`，`path` 指向已有的 VSLB。

```cpp
using namespace vsl::wire;
ModelView live(model);
auto snapshot = FrozenModel(model).view();
auto mapped = MappedModel(path).view();
auto field = [](const ModelView& v) {
    return v.value(v.find_child(v.child_at(0, 0), "F_0"));
};
```

父 ID 0 表示根列表。`find_child` 按末段名称顺序匹配，返回第一个命中，0 表示未找到。`value` 返回可选值，位置清零。字符串载荷通过同一视图的 `str` 解引用。不可跨视图复用 ID。编辑视图借用模型，读取时不得并发修改。冻结视图持有独立编码，映射视图持有只读映射，二者都会执行 `open_verified`，计入一次线性校验和临时空间。映射存续期间不得截断或改写文件。保留视图以维持返回字符串的有效期。

## 同构数值表

包含 `vsl/wire/layout.hpp`。每个直接子节点代表一行，行内字段按末段名称映射到声明顺序。要求非空表和完整字段集，拒绝重复、多余、缺失或类型不符的字段。整数和浮点分别使用 `i64` 和 `double`。布尔列接受整数 0 和 1，占一个字节。字符串、引用和复合值继续使用模型视图。

```cpp
using namespace vsl;
using namespace vsl::wire;
const FieldSpec schema[] = {{"id", ColumnType::Int}, {"x", ColumnType::Float}};
auto table = ScalarTable::compile(live, 0, schema, LayoutKind::AoSoA, 8);
auto x = std::get<double>(table.at(0, 1));
auto plan = table.plan();
auto again = plan.read(table.bytes(), 0, 1);
```

`Compact` 紧排字段，`Native` 使用本机标量对齐和行尾填充。两者按行存储。`SoA` 将各列按 64 字节对齐，`AoSoA` 按块组织列，默认每块 8 行。列式布局将常量保存在计划中。编译期间构造临时列，完成后表可独立于原模型读取。

基准中的 90,000 个整数均按 8 字节存储，四种布局的有效载荷均为 720,000 字节。此数值不包含计划、对齐用的额外空间、行名、源码、位置或原模型。只需数值时才适合释放原模型。

可将 `bytes()` 原样保存，使用 `plan.read(mapping.bytes(), row, field)` 直接读取只读映射。必须另行保留相匹配的计划和相同的主机字节序及 ABI。读取会校验总长度与下标，无法识别等长但布局不同的内容。全常量表允许零字节载荷，直接用空跨度读取。需要自描述、跨平台的持久化时使用 VSLB。
