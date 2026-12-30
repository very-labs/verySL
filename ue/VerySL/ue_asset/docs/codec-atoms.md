# CodecAtom：复用二进制布局

`CodecAtom` 命名一个布局，不注册 UE 类。`CodecField` 用 `Layout` 选择布局，或继续内联 `Wire`，不能混用。版本条件 `When` 只写在字段上。

```vsl
package /example
using /ue/bootstrap/codec

Number : CodecAtom { Wire = .IntProperty }
Row : CodecAtom {
    Wire = .Record
    Members { Count = Number, Code { Wire = .ByteProperty } }
}
Rows : CodecAtom { Wire = .ArrayProperty, Element = Row }
Lookup : CodecAtom { Wire = .MapProperty, Key = Number, Value = Rows }

SampleTail : CodecSchema {
    TargetClass = /Script/Test.Sample
    Data : CodecField { Layout = Lookup, PlanWritable = true, When { MinUE5 = 1000 } }
}
```

`Record` 按 `Members` 声明顺序连续读写，不加长度、标签或对齐；至少一个成员，名称最多 256 字节，编辑时需保留名称与顺序。示例 `Data` 的值形如 `[{ key = 7, val = [{ Count = 32, Code = 5 }] }]`。数组和映射仍使用原有计数及值格式，映射键必须是标量。`Element`、`Key`、`Value` 和记录成员都支持引用或匿名布局。`Custom` 只允许在字段内联；含 `Bytes` 的整个字段在资产视图隐藏且不可改写。

`load_schema_text` 一次解析一个文件，可先加载原子库。`load_directories` 先收集同层全部目录，再解析引用；同包用 `Rows`，跨包用 `/example/Rows`，不从 `using` 猜测。覆盖层可以引用下层原子，但必须覆盖已有的完整 UE 类路径；不能替换原子，改布局时请使用新名字。冲突、未解析引用、循环、超过 8 层嵌套（根为 0）或每层展开超过 65,536 个布局节点都会拒绝整批，包括未使用的原子。

CLI 默认使用内置布局。显式 `--codecs` 指定整个新增层；如果还要引用内置原子，需同时传入内置目录。`--fork-codecs` 与 `--override-codecs` 依次覆盖整类。参见[内置字符串表](../profiles/built-in/serialization/codecs/string_table.vsl)与[项目覆盖层](../examples/string-table/overrides/table.vsl)。字段可以用 `When` 按包版本、标志和自定义版本选择布局；`BeforeCustom` 为不含上界，缺失版本按 -1 判断，需要版本存在时另加 `HasCustom`。

## 从计划选中一个子值

下面是针对上例 `Data` 的[离线计划](asset-plans.md)。`7` 是映射键，`0` 是数组下标，`"Count"` 是记录成员；三者的含义由布局决定，不把字符串当成脚本解释。

```vsl
package /Game/Example/Item
Edit : UEApply { Class = /Script/Test.Sample, Steps = [Change] }
Location = [7, 0, "Count"]
Change : NativeSet { Schema = SampleTail, Field = Data, Path = ${Location}, Value = 33 }
```

- `PlanWritable` 只允许写在 `CodecField`，默认 `false`。它仅授权 `NativeSet`，既不改变底层 `decode_tail`、`encode_tail`、`rewrite_tail`，也不控制领域专用操作。复用一个原子不会继承其他字段的权限。
- 类与布局名必须精确匹配，字段必须在该版本激活，尾部必须完整解码。省略 `Path` 表示整个字段；显式路径由 1–8 个字符串或整数构成，只能定位已有且唯一的值。Map 按同类型键查值，Array 从零计数，Record 按名称查找。
- 含 `Bytes` 或 `Custom` 的字段不允许 `NativeSet`。替换的子树不能包含 `Guid`、`NameProperty` 或 `PackageIndex`，即使传入的身份值看似相同。保留这些成员的同时可以单独更新同级普通值。字符串表不允许借整字段替换删除原键，删键请用 `RemoveString`。

## 字节保留与复读

`read_export_tail` 处理前缀，`rewrite_tail` 的原始输入从前缀之后开始。未改的普通顶层字段复用原片段；改动集合或记录时，按记录成员、数组位置和映射键复用内容未变的 `FString` 原编码，包括宽字符形式的 ASCII 和非规范空串。自定义字段使用专用钩子。候选复读后必须与请求的模型结构相等，有损转换拒绝写回。

映射在读写时均校验重复键。相同字符串的窄、宽编码视为同键，浮点正负零视为同键；有包上下文时，名称按 ASCII 大小写折叠并保留实例编号。`MetaData.Objects` 的多个空所有者是读取例外，存在未解析所有者时该映射不可改写。参见[布局测试](../tests/test_codec_runtime.cpp)和[路径及整包保护测试](../tests/test_offline_apply.cpp)。
