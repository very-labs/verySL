# v0.5 示例（已迁移）

目录名保留原提案编号，示例使用[当前元信息语法](../../docs/metadata.md)。`cross-file` 示例需在同一工作区加载两个文件。

| 文件 | 展示 |
|---|---|
| `01-basic.vsl` | 成员 annotation、Type 分类、`base` 扩展、命名实例引用 |
| `02-multiple.vsl` | 一个 ident 上多个分类 + 多个引用；嵌套成员的 annotation |
| `03-no-meta-in-meta.vsl` | annotation payload 内只有数据，不能再挂载 |
| `04-types.vsl` | 四族作为普通 Type；`base` 多继承 |
| `cross-file/` | `#[!/std/meta/theme]` 引用文件外的声明 |
