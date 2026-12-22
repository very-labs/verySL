# v0.6 示例（已迁移）

目录名保留原提案编号，示例使用[当前元信息语法](../../docs/metadata.md)。`cross-file` 示例需在同一工作区加载两个文件。

| 文件 | 展示 |
|---|---|
| `01-decorators.vsl` | 交叠前置挂载和单项引用 `#[!theme]` |
| `02-inline-and-nested.vsl` | 同一行紧凑 + 嵌套成员 decorator |
| `03-no-meta-in-meta.vsl` | payload 内只有数据，不能再挂载 |
| `04-types.vsl` | 四族作为 Type，`base` 多继承 |
| `cross-file/` | `using` 引入类型，`#[!/std/meta/theme]` 显式引用元信息 |
