# prototype/ — 非规范性参考原型

这个目录**不是** verySL 的实现，是用 Python 写的正确性验证器：

- 验证 [docs/spec.md](../docs/spec.md) 的 v0.7 文法与统一寻址；
- 证明 `print(parse(...))` 到达定点、模型相等；
- 证明模型可以无损、确定地编码为 VSLB，并做 Merkle diff / patch
  （[docs/wire-format.md](../docs/wire-format.md)）。

规范以 `docs/spec.md` 与 `grammar/verysl.ebnf` 为准。原型与规范冲突时，修原型。

## 用法

```bash
python3 prototype/vsl.py check examples/01-minimal.vsl
python3 prototype/vsl.py ast   examples/02-graph.vsl
python3 prototype/vsl.py fmt   examples/proposal-v0.7/01-quoted.vsl
python3 prototype/vsl.py hash  examples/proposal-v0.7/08-flow.vsl
python3 prototype/vsl.py diff  A.vsl B.vsl
```

## 测试

```bash
python3 -m unittest discover -s prototype/tests -v
```

测试分六组：

| 组 | 内容 |
|---|---|
| Example | 全部示例可解析；print→parse 模型相等；打印定点 |
| Tokenizer | 注释/`;`、换行分隔、`<...>` 抑制、quoted ident、`\x/\u/\U`、围栏边距 |
| Entry/Decorator | 命名/匿名 Entry、值位 EntryValue、仅前置的挂载、E0107/E0115/E0130–E0136 |
| Addressing/Eval | `/`、`./`、`../`、`.`、`..`、`#N`、`${ref}`、`"${ref}"` |
| Printer | 引号择形、数字规范、围栏往返、表格多行、元信息声明及挂载顺序 |
| VSLB/Diff | 示例 encode/decode 模型相等；确定性字节；Merkle hash；diff/patch 往返 |

## 已实现（C0 + C1 + C1W 参考）

- v0.7 词法：IDENT / QIDENT / INT / FLOAT / STRING / fence / 注释 / `;` /
  `${ref}` / `\x` `\u` `\U`；
- **一个 Entry**：命名或匿名；任何 Entry 可前置 decorator，
  包括 `PrintString { ... }`、`<- Result`、值位 `Clamp { ... }`、`package`/`using`；
- **一个 Container**：`{}` / `[]` / `()`，对象键与根名字唯一，列表允许同名或匿名，按全部元素的零基位置 `.#N` 寻址，单例也须显式选择位置；
- **元信息**：`#[Tag, Label("x"), Range{ min = 0 }, Tags[1, 2], { note = "ok" }, !0]` 按顺序挂载，单独引用可用 `#[!ref]`。文件级声明如 `!ref = [ReadOnly]`、`!0 = [!ref, Shared]` 独立于普通条目，允许前向引用。`Document.expanded_mounts()` 按声明顺序展开本地引用，拒绝重复声明、缺失目标和循环，绝对路径引用保留给工作区解析；
- 统一寻址：`/`、`./`、`../`、`.`、`..`、`Name`、`#N`；`...P` 报 E0115；
- 规范打印 + 定点；
- VSLB 平坦 arena 参考实现（字符串表、Entry/Container/Mount/Tail/Type/Value/Ref、
  CHLD、ROOT、META、HASH）与 Merkle diff/patch。

## 已知限制（有意为之）

- **不做 L2–L4**：不加载 Profile、不检查类型/域、不做规则展开；`A.B` 只是路径。
- **不保留注释**：注释在 tokenizer 里丢弃。
- **围栏信息标签丢失**：`"""hlsl` 的 `hlsl` 不入模型；打印不输出。
- **VSLB 是参考编码**：布局比 C++ 优化实现简单，**不保证逐字节兼容**；
  没有 INDX/SPAN/SRCE/零拷贝；只验证模型契约与 diff 语义。
- **没有多文件解析**：`using` 只记录，不加载。
- **没有二级 meta**（有意）：annotation payload 里不能嵌套 `#[...]`。
- **模型相等是结构相等**：dataclass 相等，不是语义等价。

## 代码地图

| 文件 | 内容 |
|---|---|
| `vsl.py` | tokenizer + Entry/Container/Mount 模型 + parser + printer + CLI |
| `vslb.py` | VSLB 参考 encoder/decoder（平坦 arena、字符串表、CHLD、ROOT、META、HASH） |
| `vsldiff.py` | Merkle diff / patch 参考实现 |
| `test_vsl.py` | 文本解析/打印/诊断/寻址/decorator |
| `test_vslb.py` | 二进制往返/确定性 |
| `test_diff.py` | Merkle diff / patch 往返 |

先读 `Tokenizer.run()` → `Parser.parse_entry()` → `print_document()`，
三者对应规范 §3–§12；`vslb.py` 的 `Encoder.add_entry` / `Decoder.entry` 对应 §13 与 07。
