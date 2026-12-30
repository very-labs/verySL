# 在原包上逐路径写回

**先区分改值、联动和清理。** 一个属性在正文可见，不代表它有独立存储位。原值能解码，也不代表任意新引用能放进去。保留原件，用匹配的反射和布局配置写到另一个文件。需要 UE 编译、派生数据或运行效果时，另在隔离工程中加载、保存、重开并检查相应对象。

## 选入口

| 要做的事 | 从哪里开始 | 不会自动完成的事 |
|---|---|---|
| 修改已有对象的正文 | `export` → 改现有值 → `rebuild --base`；差量用 `patch` | 增删对象、重新编译蓝图、迁移旧正文 |
| 精确选择已有标签 | `patch-prop` 或 [FieldEdit](../include/vsl/ext/ue_asset/package_edit.hpp) | 猜同名标签、把数组元素序号当作标签序号 |
| 需要新导入、软路径或包内对象 | [先准备依赖](offline-imports.md)，再读中间包并赋值 | 不能只追加表项而不改字段，也不能假设会移除旧依赖 |
| 维护图、资产结构或事件关系 | 优先用[资产计划](asset-plans.md)，或相应结构的受检联动写回 | 任意修改字节、只改相互依赖的一端、伪造函数或子对象 |
| 查明没有写入的原因 | `export --view fields`、`--view package`、`--view diagnostic` 或 `inspect` | 诊断和包表不是可写视图，继承的生效值也不是原包中的标签 |

```sh
tool=build/extensions/ue_asset/vsl-ue
out=build/tests/offline-edits
mkdir -p "$out"
"$tool" export "$asset" --bootstrap "$UE_BOOTSTRAP" --out "$out/asset.vsl"
"$tool" export "$asset" --bootstrap "$UE_BOOTSTRAP" --view fields --out "$out/fields.vsl"
```

把导出的正文复制为 `edited.vsl`，只修改有绑定的值。下列两种写法各自从原件开始，第二种使用从字段投影核实的导出下标、顶层标签序号、属性名及完整的新属性值，并非把第一种的结果继续打补丁。

```sh
"$tool" rebuild "$out/edited.vsl" --base "$asset" --bootstrap "$UE_BOOTSTRAP" --out "$out/from-body.uasset"
"$tool" patch-prop "$asset" --bootstrap "$UE_BOOTSTRAP" --export "$object_index" \
  --prop "$field" --ordinal "$ordinal" --type vsl --value "$value" --out "$out/from-field.uasset"
```

- `export` 和 `patch` 默认使用 `asset`。`fields` 和 `raw` 需两端显式选择，能力见[视图与原包写回](ue-asset-bridge.md#原包写回)。使用了 `--pkg`、`--override-bootstrap` 或自定义布局时，基线和重建必须用相同配置。不要修改 `SourceBlake3` 绕过基线校验。
- 使用现行 UE 名称及类型元信息，如 `#[{ Class = MaterialInstanceConstant }]` 和 `#[{ MetaClass = BlueprintGeneratedClass }]`。保留 `using`、对象顺序、类和原型关系；不再识别旧类型标记、旧输出次序和旧视图开关。旧文本和差量应从原包重新生成。按真实文件版本解析 UE 旧磁盘布局与兼容旧文本是两件事。
- `--export` 数字和 `--ordinal` 从 0 起；`--array-index` 是静态数组下标。`--type obj` 使用有符号 `FPackageIndex`：0 为空，正负号分别指向导出和导入，绝对值从 1 起。嵌套值按其真实声明校验，不能用一个格式正确的字符串代替对象身份。显式 `--allow-container-changes` 只打开已实现的操作，仍检查元素类型、键冲突、顺序、所有权及关联数据。

## 怎样确认确实写进了包

1. 使用 [PackageReadOptions](../include/vsl/ext/ue_asset/package.hpp) 加载匹配的 `reflection`。先读源包，按导出、顶层属性名、静态下标、标签序号和类型核实身份。修改某个成员时传回完整属性，不能把统计表中的 `[]` 当成实例下标。
2. 若需准备，先从真实对象、快照或目标包得到中间包及准备凭据。**中间包是新的编辑基线**：重新读取、取得实际索引或路径、重新投影正文。导入、软路径、图集与[包内子对象](../include/vsl/ext/ue_asset/local_export.hpp)各有自己的适用范围和还原顺序。
3. 字段走 `prepare_field_edit` → `rewrite_ue_uasset_exports`，正文走 `export_ue_edit_model` → `rewrite_ue_edit_model`。两者必须从同一份基线出发。修改名称表、空软路径槽、特殊布局或清理标签时，按接口要求给正写的 `opts.receipt` 提供 `PackageEditReceipt`。确需挪动已识别载荷才开启[显式重定位](verified-bulk.md)，不能对未知偏移猜位置。
4. 复读候选包，核对目标确实不同且等于期望值，检查相邻标签、未涉及的导出、表和尾部。重定位后的归一化数据只用于比较。正文重新投影必须消费全部请求；“没有变化”返回原字节不能算实改。
5. 撤销从候选包重新读取。按需把同一凭据传给逆向准备的 `FieldEdit::undo` 和写包时的 `opts.undo`，或正文逆写的 `opts.undo`。逆向正文使用候选包的绑定。凭据用于验证精确逆改，不能代替原值、原模型或原件。先逆改字段得到中间包，再按准备的逆序调用相应凭据的 `restore`，最终逐字节比较整包。不要用修改后的包直接移除仍有引用的依赖。

### 常见边界

| 类型 | 必须核对 |
|---|---|
| 枚举、文本及旧结构 | 用真实枚举声明或[用户枚举快照](bootstrap.md)，拒绝越界及哨兵。格式化文本保留历史类型、参数和占位符的对应关系。旧引脚只写该版本实际保存的标志。 |
| 对象、接口、类及委托 | 对照完整类路径、父类、可创建性、接口和真实签名。`CPF_NonNullable` 禁止置空。生成类、默认对象与实例不是同一个对象。没有证据时不猜生成类或补函数。 |
| 结构、集合及缓存 | `InstancedStruct` 按具体结构和长度处理，改键不能造成重复。交换、移除空槽和 `FieldEdit::prune_empty_cache` 各有不同条件；仅对已证实的空缓存或默认标签执行清理，不能给临时引用随意分配持久对象。 |
| 材质与纹理图 | 区分输入、输出编号、通道、所属对象和集合。准备材质常量要求已有合适的空集合；纹理图节点替换需同步节点、引脚和表达式。 |
| 物理、表、导航与动画 | 涉及刚体目录、包注册表、导航原生尾部、通知时间及链接时使用对应联动操作；不能拆开只改标签。预览组件不是运行时碰撞结果。 |
| 事件与绑定 | 检查所属蓝图、真实端点、函数、字段路径、引脚和负载。解除一整组绑定、删除默认标签、重排委托都不是给单独的函数名赋值。生成类镜像可能在 UE 重新编译后被覆盖。 |

### 材质输入换接

旧 `Inputs`、`FunctionInputs` 数组只有在表达式类、字段声明、磁盘元素标签及长度相符时才补全类型。支持 `ExpressionInput` 和 `CustomInput`、`SwitchCustomInput`、`FunctionExpressionInput` 内的 `Input`。保留原数组头和元素布局；不能把类型不明的结构数组当作一串等长输入。

使用原生材质输入序列化的 UE4 包中，`FrameworkObject` 早于 `PinsStoreFName`（31，含尚未登记该版本的包）时，`InputName` 按 `FString` 读取。名称后的掩码和常量按实际串长定位。未改名时保留空串、窄串或宽串的原字节；改名只接受原串可重建、编码和长度不变且能回读的值。新版输入按 `FName` 的名表索引和编号读写，不在两种布局之间猜测。

静态输出编号用反射中的节点输出表检查。给表达式换源时，从候选源沿原图可见引用向上检查，拒绝回到宿主、上游环及无法展开的输入。`MaterialExpressionGetMaterialAttributes` 的第 0 项是整体输出，编号 `n > 0` 对应 `AttributeGetTypes[n - 1]`。只在原、目标节点和上游属于同一表达式集合、属性标识与输出表吻合时，允许未命名、无掩码的 `ExpressionInput` 保持编号换接同一属性。不能据此给空输入指定任意动态编号，或只改 `OutputIndex`。

这是基于原包的一次端点检查，不能把几个单独通过的改动当成组合后无环、类型和维度必然相容。写回不重建材质依赖表、`StateId` 或着色器。需要运行效果时，在 UE 中重开并检查实际输入、编译和渲染结果。

## 重放和核算

[首次基线](offline-coverage.md)的键是类、成员路径和完整类型签名，而不是实例数。原缺口表保留第一次选择的 `Source / Export / Ordinal / ValueId`。源路径由从 1 开始的输入根编号和相对路径组成；`ValueId` 是该属性投影中从 1 开始的模型值编号，不是字节偏移。重新解析导致编号改变时要保存显式映射，不能另选一个更易写的实例。

先按[构建及全库复跑](offline-coverage.md#复跑)得到清单。下面的专项命令使用 Bash；若无额外声明层则去掉 `--project-bootstrap`。`test_offline_corpus` 的层参数放在模式前，按实际顺序重复。根目录必须互不重叠；追加依赖根时不要改变已有根的编号。

```sh
probe=build/extensions/ue_asset/test_offline_corpus
run=("$probe" "$UE_BOOTSTRAP" --project-bootstrap "$project_types")
roots=("$UE_ENGINE/Content" "$UE_ENGINE/Plugins")
"${run[@]}" --field-witnesses "$cases" "${roots[@]}" > "$out/field.out.jsonl" &&
"${run[@]}" --asset-paths-solo "$out/field.out.jsonl" "${roots[@]}" > "$out/body.out.jsonl" &&
python3 -B ue/VerySL/ue_asset/tests/offline_witness_report.py \
  --witness-fields "$out/field.out.jsonl" --witness-assets "$out/body.out.jsonl" --out "$out/check"
```

- `$cases` 是从清单中抽出的 `kind=Path` 行，每行一个 JSON 对象。保留 `class`、`field`、`type`、`member`、`signature`、`operation`、`source`、`export`、`ordinal`、`value`。每片只用一种操作：`value` 改一个值、`record` 走受检的记录联动、`prune` 删除指定的空或默认标签。后两种不是任意记录的通用编辑器。正文只重放字段结果中已通过的行。
- 指定已有对象时，`target` 用与包完全一致的 `Import:-N:Name` 或 `Export:N:Name`，只用于 `value`。新目标使用完整对象路径，按需提供 `target_source`，图集还需 `curve_source`；两者都按输入根编号取真实包。没有对应目标时不得编造样本。
- 两份输出的操作、路径、位置、依赖、改动类别及整包结果摘要必须一致。报告拒绝缺行、重复行、混入异常、批宽不为 1 或摘要不一致。接受单个完整分片，也可传只含相应结果的目录，按 `*.out.jsonl` 读取。每个分片都要有自己的 `Total`，不要拼接多个分片冒充一份结果。

完整对照在同一命令上增加以下选项：

| 选项 | 输入与用途 |
|---|---|
| `--inventory`、`--assets` | 当前 `--field-paths` 完整清单与自动正文结果。可复用专项中同一位置、同一目标的单值正文；其余自动通过的值都须提供正文结果，不能重叠。`--asset-paths` 可能合并同导出内的多个改动，独立实测用 `--asset-paths-solo`。 |
| `--previous`、`--positions` | 首次缺口 CSV 与逐行的 `kind=Position` 映射。`old` 和 `current` 用原始 `Path` 对象。只容许同一源包、导出、属性和类型下的重新编号或原片展开后的子成员；确知原版本未存储才用 `current=null`。 |
| `--same-fields`、`--same-assets` | 当前自动缺口另选了实例时，为当前实例提供独立证据；不替换首次位置。 |
| `--alternative-fields`、`--alternative-assets` | 首次实改为清空或空串时，另做同实例、同键的非空引用替换，结果摘要须不同。两份证据并列，不新增路径数。 |

`original-gaps.csv` 保留原顺序、原失败原因、重新定位、首次实改及同位替代。`直接赋值依据` 只记原签名、同实例、目标确有变化的 `value`，效果限 `replace` 或 `fill`，并且无依赖准备、扩名、显式容器模式、字段撤销凭据或重定位。空白表示没有满足这组条件的证据，不等于不能编辑。`replace` 是模型值发生变化，可能是数字变为零或布尔翻转，并不保证业务含义。`witnesses.csv`、`replacements.csv` 分别给出独立专项和替代；`field-gaps.csv` 对照当前自动清单，不能拿来替换原分母。

## 首次缺口复验结果

以 UE 5.8.4（CL 58902052）引擎和插件的 16,507 个包为样本，保留[首次盘点](offline-coverage.md)的 26,790 条缺口。26,713 条命中原编号，63 条在同一标签下重定位值编号，9 条从原片展开到 `VarType.Const` 或 `PinType.Const`，另 5 条没有存储位。前三类在字段和资产正文分别改写，改后整包摘要相同，逆改均恢复原字节。**没有把这些结果一律算作直接赋值。**

下表每行互斥。首次只能证明单值清空或空串的 5,704 条中，有 838 条另做了同一实例的非空引用替换。表中优先取非空替换，不重复计数。

| 已有证据 | 条数 | 限制 |
|---|---:|---|
| 直接赋值 | 13,560 | 首次实改 13,104，另有 456 条使用包内已有引用替换 |
| 有条件的单值赋值 | 4,112 | 扩名 3,091、显式容器 409、凭据或重定位 63、准备依赖 549 |
| 仅验证清空或空串 | 4,866 | 不能据此选择非空替代对象 |
| 联动修改 | 2,262 | 其中 83 条先准备依赖，不能拆成独立写入 |
| 重排或交换、删除成员或槽位 | 56 | 34 条改变顺序或交换，22 条移除目标或槽位 |
| 删除空缓存或默认标签 | 1,920 | 不是给缓存赋值 |
| 原片展开后改子值 | 9 | 不是任意替换原片 |
| 原版未序列化 | 5 | 其他实例或迁移副本不计入原位成功 |

最后 5 条是旧 `EdGraphPinType` 的标志：宏实例 `ResolvedWildcardType` 和选择节点 `IndexPinType` 各缺 `ObjectWrapper`、`SinglePrecision`，临时变量 `VariableType` 缺 `SinglePrecision`。前者需要 `ReleaseObject >= 32`，后者需要 `UE5ReleaseStream >= 36`。原件试写均拒绝且未触碰输出。在独立副本经 UE 重存、按节点 GUID 重新定位后，2 条单值修改又经 UE 保存重开保留，3 条仅验证结构联动。不能为旧包硬插标志，或强改选择节点的类别来声称支持原字段。
