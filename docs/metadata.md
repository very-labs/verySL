# 元信息：分组、引用和独立声明

`#[...]` 是挂载元信息的唯一入口。`!` 指向元信息声明，不查找同名对象。组内必须有至少一项，顺序有意义。分类由 Profile 类型定义，不预设业务字段。

```vsl
package /game/character

#[!Character]
Character : Struct {
    #[ReadOnly, Unique]
    Id : uint64

    #[!Health, Unit("HP")]
    Health : float32

    #[!0]
    Armor : float32
}

!Character = [DisplayName("角色")]
!Health = [
    !0
    DisplayName("生命值")
    Range{ min = 0, max = 100 }
]
!0 = [Editable, Replicated]
```

`Character` 是一个普通对象；`!Character` 是一个元信息声明。后者不进入普通根列表、不占对象名，也不影响普通列表元素的索引。`Health` 按顺序使用 `Editable`、`Replicated`、`DisplayName`、`Range`、`Unit`。`Armor` 只使用共享的前两项。打印和序列化保留共享引用，不把每个使用点改成多份副本。

## 挂载和声明

| 写法 | 含义 |
|---|---|
| `#[ReadOnly]` | 无参数分类 |
| `#[Align(16)]` | 单个值 |
| `#[Range{ min = 0, max = 10 }]` | 具名对象参数 |
| `#[Choices[1, 2, 3]]` | 单个分类的列表参数；不是三个元信息项 |
| `#[{ label = "ID" }]` | 匿名对象 |
| `#[!Common, ReadOnly]` | 引用和内联项按原序组合 |
| `#[!Common]` | 仅引用，与其他挂载使用同一个入口 |
| `!Common = [ReadOnly]` | 文档顶层声明，不需要宿主 |

- 组内项目以逗号或换行分隔，允许尾逗号。对象、列表和单值载荷内部都是数据，不能再挂载元信息。引用不能附带参数。
- 分组可前置绑定下一项宿主；后置位置仅允许纯引用形态的 `#[!ref]` 组（如 `X = 1 #[!Common]`、`#[A] X = 1 #[!0]`），会按源码顺序接在同一宿主已有前置项之后。非引用项后置仍报 `E0135`。`#[!0]` 引用元信息声明，`Items.#0` 访问数据列表首项，二者没有关系。
- 声明可放在文件末尾，可前向引用、共享、组合。每个名字只能声明一次，不允许循环引用。普通变量、对象、类型和 `using` 导入的同名对象不会隐式成为声明。
- 纯数字标识如 `!0` 只在声明文档有效，不是根条目下标。单文件接口不会查找其他文档。包级接口可用 `#[!theme]` 查询同包其他分片的命名声明；跨包使用显式绝对路径，例如 `#[!/std/meta/theme]`，并在输入表中加载目标文档。参见[跨文件示例](../examples/proposal-v0.7/cross-file/)。
- 语法通过与引用解析成功是两件事。格式化检查语法；解析引用和校验类型需要语义分析及相应的 Profile、工作区上下文。

## 从旧文本迁移

`@` 预留。单引用和混合引用都放在 `#[...]` 中。迁移后置引用时，把它放在同一宿主已有的前置项之后，保持原挂载顺序。原先作为引用目标的普通对象不会自动变成元信息声明。

| 旧文本（不再接受） | 新文本 |
|---|---|
| `@[ReadOnly]` | `#[ReadOnly]` |
| `@!Common` | `#[!Common]` |
| `@[A] X = 1 @!0` | `#[A, !0] X = 1` |
| `@Tag @Align(8)` | `#[Tag, Align(8)]` |
| `@Doc{ text = "HP" }` | `#[Doc{ text = "HP" }]` |
| `@Options[1, 2]` | `#[Options[1, 2]]` |
| `@{ key = "x" }` | `#[{ key = "x" }]` |
| `theme : Theme { color = "red" }` 充当 `@!theme` 的目标 | `!theme = [Theme{ color = "red" }]` |

[主文法](../grammar/verysl.ebnf) · [完整语言规范](spec.md) · [元信息示例](../examples/09-metadata.vsl)
