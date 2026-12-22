# v0.4 示例（已迁移）

目录名保留原提案编号，示例使用[当前元信息语法](../../docs/metadata.md)。`cross-file` 示例需在同一工作区加载两个文件。

| 文件 | 展示 |
|---|---|
| `01-inline-and-ref.vsl` | `#[Doc{...}]` 内联实例 + `#[!theme]` 命名引用；分类 `base` 扩展 |
| `02-categories.vsl` | 分类声明、`base`、`open`、`merge`；分类内联 + 引用 |
| `03-no-meta-in-meta.vsl` | meta 是纯数据：`i18n` / `note` 是成员，不是另一个挂载 |
| `04-mount-positions.vsl` | 在值、引用、方向、body 前挂载分组 |
| `cross-file/` | `#[!/std/ui/theme]` 引用外部声明；`!layout` 为本地声明 |
