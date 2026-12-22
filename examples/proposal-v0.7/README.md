# v0.7 示例（已迁移）

目录名保留原提案编号，示例使用[当前元信息语法](../../docs/metadata.md)。`cross-file` 示例需在同一工作区加载两个文件。

| 文件 | 展示 |
|---|---|
| `01-quoted.vsl` | 反引号 quoted ident；`A.B` 是一个 segment，`.child` 是子成员 |
| `02-decorators.vsl` | 多个前置分组及嵌套成员 |
| `03-separators.vsl` | 组内和宿主间的分隔符 |
| `04-types.vsl` | 四族是普通 Type；`base` 扩展；typed definition |
| `05-no-meta-in-meta.vsl` | payload 内只有数据，不能再挂载 |
| `06-object-model.vsl` | 对象模型：frame Object、Panel/Title/link Object、命名边 |
| `07-inline-meta.vsl` | 命名 Entry 与值位 EntryValue 两种 meta：`#[Doc{...}]` 可直接挂在 `Consumer { ... }` 前 |
| `08-flow.vsl` | `=> [...]` 顺序体：命名调用与裸返回共用零基位置 |
| `09-inheritance.vsl` | Type `base` 继承 + Type 实例化；`base = theme` 只是 L4 数据，不是对象原型链 |
| `10-scope.vsl` | `.Health` self、`..Health` parent、`Health` scope chain |
| `cross-file/` | `using` 引入 Type，`#[!/std/meta/theme]` 显式引用元信息 |
