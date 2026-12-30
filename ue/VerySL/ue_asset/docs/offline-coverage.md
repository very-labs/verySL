# UE 离线读取和写回：逐类型与逐路径基线

本文保留首次盘点的分母、抽样条件和当时的限制。现行编辑入口、原位逐项复验、联动与清理的区别见[逐路径写回](offline-path-writes.md)。历史比例不能当成现行能力，也不能把历次通过数相加。

2026-12-28，macOS arm64，UE 5.8.4（CL 58902052），配套 v2 反射快照。本轮递归读取引擎 Content 与 Plugins：16,375 个 `.uasset`、132 个 `.umap`，**16,507 个包全部可读**。原资产只读，离线改值在内存完成；引擎验收使用新建的临时工程。包内保存版本各不相同，安装版本不代表每份资产的写入版本。

**结论：可以基于原包改已验证字段，不可以按类名开放整包保存。** 三组离线改值合计覆盖 **12,275 个包、236,768 个导出、2,284 个类键**（分别去重）。每个成功批次都复读新值，再把原值写回，整包逐字节恢复。另有 **9 类**指定操作经 UE 加载、重存、再加载；不能把离线结果当作同等的引擎验证。

2026-12-30 首轮[逐路径实改](#逐路径实改)在同一批包中找到 **116,031** 条不同的值路径，**91,405** 条单独改值后整包还原，**89,241** 条还经资产正文写回。原缺口固定为 **26,790** 条：字段未过 24,626，字段已过但正文未过 2,164。每条只需一个实例，不能外推到所有实例。另见[组合计划及 7 类资产的只读验收](asset-plans.md)、[引用准备](offline-imports.md)与[显式重定位](verified-bulk.md)。

同一批资产与上一轮对比：未注册余段从 29,768 减至 9,204（减少 69.1%），顶层回退从 14,864 减至 5,647（减少 62.0%），含未展开子值的顶层属性从 25,730 减至 24,181。新增的可读项包括只读摘要，不能把这些差额当成可编辑数。

## 怎么查一个类型

- [逐类型清单](offline-coverage-types.csv)（23,102 条）：先按完整路径查 `类型`，看 `Export`、`标准标签`、`特殊前缀`，再看回退、`未注册余段`、独编和实际改值。例：`/Script/Engine.Material` 有 1,543 次布尔成功、1,660 个余段独编一致，但仍有 2,015 个顶层属性回退；材质缓存不能随意改写。`StaticMeshComponent` 的结果不适用于 `StaticMesh`。
- [逐字段与签名清单](offline-coverage-fields.csv)（1,768 行）：先查 `Property`，再按 `StructSignature` 或 `Container` 查磁盘签名。`StructName` 仅用于汇总，不能把同名或旧版无模块名的结构认作同一布局。`NativeStruct` 是同时满足模块、原生标记和宽度的子集。各组有重叠，不能相加。
- [命令示例](../README.md#editing-an-existing-package)和[保存约束](ue-asset-bridge.md#原包写回)说明怎样产生绑定原包的编辑模型。[修复前审查](offline-read-write-audit.md)及旧表保留为历史基线。

逐条枚举反射中的 **20,950** 个类型：Class 9,213、Struct 8,089、Enum 3,144、Delegate 504。Class 有 1,383 个同路径直接样本，其余 7,830 个没有直接样本，含抽象类。其他三种通常出现在字段或签名中，不能拿独立 Export 数判定支持程度。反射字段数来自该行的声明，不是实例实际序列化的字段数。

另有 784 个没有按原字符串匹配快照的导入路径 `ExportClass`，以及 1,368 个包内 `LocalClass`。后者用短名和包相对键的摘要前缀区分，不是可持久引用的对象路径。类型表中空白表示没有相应证据，数字 0 表示本轮未观察到。`直接声明` 按注册目标统计，`实测派发目标` 可为基类；66 个内置目标中 44 个限制为本类，64 个有实际非空负载，`StringTable` 和 `TextureCubeArray` 仍缺样本。

## 读取到了哪一层

| 1,570,313 个 Export 的入口 | 数量 | 实际含义 |
|---|---:|---|
| 标准属性标签 | 1,500,689 | 已定位到属性终止符；不保证每个值都能展开 |
| 特殊布局 | 69,315 | RigVMLink 68,809、LandscapeHeightmapTextureEdgeFixup 320、InterchangeTexture2DFactoryNode 159、NNEModelData 27；大块模型数据只定位范围 |
| 特殊前缀 | 309 | RigVM 111、RigHierarchy 198；不能完整解释后续数据 |
| 连入口都未识别 | 0 | 仅指这批样本，不把前缀识别算作完整解码 |

修复前有 75,300 个导出未能按标准标签读取。识别导入数据前置部分后，5,676 个回到标准入口，其余分别进入特殊布局和前缀路径。特殊投影默认只读；RigVMLink 的专用路径修改不等于可重建 RigVM 拓扑。

| 仅统计标准标签后的余段 | 数量 | 检查内容 |
|---|---:|---|
| 空 | 162 | 属性后没有字节 |
| 仅 UObject GUID 前缀 | 1,020,682 | 有存在标志，可能附 GUID，没有额外负载 |
| 没有注册布局 | 9,204 | 涉及 441 个类键；保留原字节，不宣称理解 |
| 匹配布局但解码拒绝 | 0 | 只统计当前版本、配置和样本 |
| 已解码并保留原片 | 470,641 | 涉及 217 个类键。原值 `rewrite_tail` 输出逐字节相同，可以直接复用原片 |

在已投影的 470,641 段中，**457,658 段独立编码后与原负载逐字节相同，并通过复读模型比对**，比上轮增加 15,609 段。测试按布局剥离 GUID 前缀，把 `current_export` 置空，调用 `encode_tail`，再在正常上下文解码。仍可使用原包名称表、索引、版本、保存在模型中的原文和未知后缀；这不是从零生成 UE 包，也不代表可以任意改值。

没有独立编码器的 **12,983** 段是 Function 7,957、InterchangeAssetImportData 3,716、蓝图本体及生成类 1,239、Dataflow 39、DataTable 32。表中“其中部分或摘要”计 12,950，按投影内的 `ReadOnlyPartial`、`ReadOnlySummary`、`OpaqueBytes` 标记统计；上述 Dataflow 中 36 个、DataTable 中 2 个带标记，其余三组全部带标记。未命中标记不等于所有内部字节都获得业务解释。

## 字段、容器与原生布局

共 **6,873,811** 个顶层属性。5,647 个值整体回退，另有 24,181 个值包含未展开的子值。按解码器显式标记统计，不把以 `hex:` 开头的普通字符串当作未知数据；不能直接与早期 322,874 个字符串前缀命中数相减。标记不是任意内部二进制块的完备清单。

| 顶层属性 | 实际出现 | 整体回退 | 含嵌套回退 | 反射辅助只读 |
|---|---:|---:|---:|---:|
| StructProperty | 1,791,802 | 3,802 | 16,921 | 63,868 |
| MapProperty | 84,628 | 1,614 | 27 | 6,736 |
| ArrayProperty | 406,117 | 230 | 7,233 | 0 |
| OptionalProperty | 5 | 1 | 0 | 0 |
| SetProperty | 318 | 0 | 0 | 0 |
| TextProperty | 8,289 | 0 | 0 | 0 |

70,604 个旧标签经反射补全后仍只读。仅当导入类、声明和字段类型相符时恢复，不按尺寸猜类型。`ExpressionInput` 共 93,643 个，解出 93,600 个，其中 57,600 个依赖反射。剩余结构回退较多的是 `ScalarMaterialInput` 908、`ColorMaterialInput` 902、`InstancedPropertyBag` 410、`Spline` 317、`TG_Variant` 226；旧式 `MapProperty(StructProperty, ObjectProperty)` 仍有 1,056 个整体回退。超出 65,536 项限制的容器不会强行展开。

| 新增或补全的字段 | 读到的内容与实测写入范围 |
|---|---|
| PCG 属性选择器 | 四种短名合计 3,901 个，全部可读，其中 3,590 个原回退值走专用解码。原片定向试验改回 3,308 个名称、292 处变长 `ExtraNames`；两组有重叠，不能相加。分层整包实改通过 196 次。 |
| 时序通道与帧范围 | `MovieSceneFloatChannel` 1,644、`MovieSceneFrameRange` 728 全部可读；其中 590 和 254 个借助反射，只读。分层整包实改分别通过 10 和 18 次。定向原片试验另覆盖 1,632 个首键、12 个默认值、724 个有界下限；4 个双开范围没有可改下限。Double 通道只有合成证据。 |
| 引脚类型 | `EdGraphPinType` 1,761 个（完整类型 1,124、反射恢复 637），包括引用、成员、容器及标志；原值逐字节一致，字段只读，不等于可修改图连接。 |
| 实例结构 | `InstancedStruct` 按完整类型、版本、大小和 17 种允许的内部结构识别。1,477 个 Map、9 个数组、1 个直接字段合计 1,498 个实例。定向恢复 3 处 `bApplyMeshSkirt` 和 1 处 `bIsDaylightSavings`；分层抽查实际命中 3 个数组。类型及其他字段不可更换，另 3 个直接字段保持回退。 |
| 时间值 | `DateTime` 8 个解出 6 个，`Timespan` 1 个解出；按有符号 64 位 `Ticks` 只读，不能据此推断全部日期布局。 |

| 抽查分组 | 列出的种类或签名 | 有真实顶层样本 | 有合格抽查 | 原值编码相同 / 抽查 |
|---|---:|---:|---:|---:|
| Property | 33 | 23 | 23 | 224 / 224 |
| StructName | 600 | 600 | 547 | 3,315 / 3,315 |
| StructSignature | 803 | 803 | 727 | 4,554 / 4,554 |
| Container | 317 | 317 | 295 | 1,968 / 1,968 |
| NativeStruct | 15 | 15 | 15 | 129 / 129 |

每个根目录内部按路径排序。前四组按键取最先遇到、已投影、非跳过且文本不超过 1 MiB 的至多 10 项，解析 VSL 值并重新编码，对照原始负载；布尔比较独立的 0/1 值。原值编码可以带只读子值，不等于实际改动。已修复最大有限单精度浮点输出后再读越界的问题。`定长标记` 共 1,525,722 个，只表示宽度，不代表可保存。

原生布局另检查 57 个声明的非零合成数据，均可解码、独编和带原片重写；另有 226 次合成单字段修改。真实现代 CoreUObject 原生标签命中 15 种、768,734 次。129 个原值编码抽查中，127 个可唯一定位并通过 `prepare_field_edit`，2 个 `Quat` 同名且同下标，按预期拒绝定位。合成样本不能代替磁盘证据。

无真实顶层样本的 10 种属性是 `AnsiStrProperty`、`ClassProperty`、`DelegateProperty`、`FieldPathProperty`、`Int16Property`、`Int64Property`、`SoftClassProperty`、`UInt16Property`、`Utf8StrProperty`、`WeakObjectProperty`。[载荷测试](../tests/test_field_codec.cpp)逐种检查原值往返、修改后恢复、拒绝非法输入和截断回退。[合成整包测试](../tests/test_ue_asset.cpp)另在含两个导出的包中验证其中 8 种的字段改值、复读和逆写还原；`ClassProperty`、`WeakObjectProperty` 可清空并复读，但正式字段接口拒绝恢复非空值，输出不变。合成结果不进入真实包统计。

## 真正改过什么

| 检查 | 结果 | 样本选择和判据 |
|---|---:|---|
| 布尔翻转 | 233,095 / 233,095 | 12,037 个包、1,372 个类键，每个导出取首个符合条件的顶层布尔，排除布局开关 |
| 变长字符串 | 1,656 / 1,680 | 成功覆盖 756 个包、822 个类键；每类最多 3 次，每个导出最多 1 次。另 5 个包中 24 次因绝对偏移拒绝重排 |
| 分层实改 | 4,327 / 4,327 | 1,635 个包、1,353 个类键、13 种顶层属性；另有 7,238 个抽样项无合格改值，未计入尝试或成功 |
| 重排保护 | 840 / 840 个包拒绝 | 每包都尝试追加名称、增大导出、插入自定义版本；拒绝时输出缓冲和索引不变 |
| 编辑视图整包原值往返 | 48 / 48 个包 | 在不超过 1 MiB、2,000 个导出的范围内，首次遇到新派发目标或特殊类时选包。打印、解析、无改重建后全包字节相同 |

三类改值分别按包批量执行。复读后核对新值、目标导出、相邻标签、原生余段和未改导出，再从新包重新编码原值，比较整包字节。各组有交集，不能把尝试数、类数或包数直接相加。布尔和字符串合计覆盖 1,759 个类键，加入分层抽查后为 2,284 个。数字只说明序列化结果，不保证修改后的业务值合理。

[分层抽查](../tests/offline_mutation.hpp)限 4 MiB、2,000 个导出以内的包，每包最多 32 项、每个导出最多一处、每个类与签名组合最多 3 项。类已抽 12 次且签名已抽 6 次后停止，优先 Optional、时序、PCG 选择器和实例结构。排除跳过值、反射补全、回退、布局选择器、歧义和超过 32 KiB 的投影。11,565 个抽样项中，空值、缺少可逆条件或尚不支持的投影不强行改写。成功项包括结构 1,400、数组 242、Map 值 53、Optional 1、名称 491、文本 201，其余是数值。分层列按外层字段归类，不是内部所有成员的覆盖证明。

### 逐路径实改

以下至“哪些操作必须拒绝”之前均为首轮记录，包含当时的枚举候选、接口限制和批次。现行工具可另用 `--asset-paths-solo` 强制每条独立回编，不用单条输入文件模拟单测。

[逐路径检查](../tests/offline_paths.hpp)不受前述分层抽查的包大小、导出数或每类配额限制。按包大小从小到大，大小相同时按输入根序号及相对路径排序。只读取引擎安装包，所有候选修改在内存完成。

| 2026-12-30，UE 5.8.4 | 清单 | 字段实改并还原 | 正文写回并还原 |
|---|---:|---:|---:|
| 有顶层标签的类键 | 3,135 | 2,907 | 2,875 |
| 有真实顶层样本的属性种类 | 23 | 22 | 20 |
| 顶层字段组 | 34,042 | 27,103 | 25,088 |
| 顶层结构签名 | 803 | 586 | 584 |
| 顶层容器签名 | 317 | 262 | 260 |
| 值路径 | 116,031 | 91,405（78.78%） | 89,241（76.91%） |

前五行的通过条件是至少一条值路径通过。6,873,811 个顶层属性实例去重后，22,856 组的已展开值路径全部通过，4,247 组部分通过，5,569 组没有通过值，1,370 组没有可枚举值。成功实例来自 3,215 个包的 7,110 个导出。包内 `RigVMMemory_Work` 和 `RigVMMemory_Literal` 占 43,347 条值路径，39,663 条通过；`/Script/` 类路径下为 23,828 / 37,229。全局路径比例不是按类平均的覆盖率。

98,161 条路径实际调用字段写入接口：91,405 条改值还原、3,726 条预期拒写、3,030 条候选被拒。其余 17,870 条未试写：9,372 条按保护规则跳过，8,498 条缺可逆候选。另有 2,514 条空投影和 756 条原片或跳过值，不计入分母。

正文重放上述 91,405 条成功路径，34,603 条单独写回，54,638 条分 474 批合并写回，合计 89,241 条通过；831 条无可见差异，1,333 条拒写，没有改后无法投影的记录。拒写按顶层属性分为 `ObjectProperty` 1,247、`ArrayProperty` 64、`MapProperty` 15、`SetProperty` 7。这里测试等价的正文改写，不代表专用引用或容器接口也拒绝。

从合并写回的 758 种完整类型签名中各选一条，在原位置单独改写正文，758 条均通过。连同首轮单改，共 35,361 条不同路径有正文单改证据，另 53,880 条仅验证了合并写回。复验不重复计入通过总数。

结构操作另计：通过插入 285、移除 283、重排 217、清空标量 Optional 3。重复键或成员 32、改委托绑定数 231、清空复杂 Optional 1 均按预期拒绝；另 90 个操作候选被拒、6 组元素相同无法验证重排。实包未命中空 Optional 的独立设置样本，合成包已覆盖两个方向。

- **清单**：按 `Class + PropertyPath + TypeSignature` 去重。类键区分包内生成类；保留非零静态下标，转义名字里的点、方括号和反斜杠。动态元素下标归为 `[]`，Map 分 `.key` 和 `.val`。签名来自包内顶层与嵌套标签，保留非零结构 GUID、旧数组的元素结构名和 `InstancedStruct` 的实际类型；无独立标签的分量不猜测标量类型。空容器、原片、跳过值单列。未序列化的默认值、原生余段内部和未知原片不进入值路径分母。
- **字段**：每个候选只改一个值。先用 `prepare_field_edit` 生成修改，再经文本和 VSLB 重编，要求修改相同。整包重建后复读整个目标字段，确认新值、标签身份、相邻标签、余段和其他导出；从新包逆写原值后比较整包字节。每条路径只需一个通过实例，此后只计出现次数；每包至多试写一次，普通拒绝最多试 8 次。某个候选被拒不等于字段永远只读。
- **资产正文**：重放已通过字段的同一包、导出、标签位置和叶值。固定原包摘要，比较改前和改后投影；正文有差异时，经文本、VSLB 和正式模型接口写回，结果必须与字段改写逐字节相同，再用新摘要逆写还原。大包可合并同一导出的互不重叠等长修改，逐项核对复读值；未通过时拆开复验。只重放一个 `Path` 行可强制单测。没有可见差异、无法投影和拒写不算正文成功。
- **拒写与操作**：`guarded` 是实测拒写且输出不变，`protected` 是按布局或身份保护而未试写，`unavailable` 是缺可逆候选，`rejected` 是候选被拒，`blocked` 是重排受限。增删、重排、重复键、Optional 有无及委托数量另算，不混入值路径。枚举仅用同一反射声明和原 NameMap 中的可见值；委托修改不证明函数签名兼容。

**旧式枚举**：对 UE5 序列化版本低于 1012、缺少模块的顶层 `ByteProperty` / `EnumProperty`，仅在原导入链为 `/Script/CoreUObject` 的 `Class` 和 `Package`、反射快照的类路径、字段名、种类、静态下标和目标枚举均匹配时补全模块。原值须为 8 字节无编号的可见 `FName`，新值须在同一枚举的可见成员和原包 NameMap 中。只在编码时补限定名，不改磁盘标签，不凭短名推断嵌套枚举，也不开放反射补全的旧结构与 Map。

**与补全前对照**：限定旧式枚举后新增 107 条通过路径（61 条 `ByteProperty`、46 条 `EnumProperty`），覆盖 61 包、83 个类键。另 202 条可确认声明但仍无可逆替代值。识别旧式结构数组元素另新增 31 条 `Guid`、2 条 `SoftObjectPath`。这些新增项均通过正文单改。早期检查中，7 个旧包的 26 条 `NiagaraVariable` 名称或数据路径虽然能改回字节，但涉及变量身份或原始数据，最终检查按专用结构保护跳过，未计作通过。

**接口引用专项**：独立检查 55 个包的 57 个非空 `InterfaceProperty` 实例，涉及 `AvaScene.PlaybackObject`、`AvaSequencePlaybackActor.SequenceProvider`、`AnimMontage.DataModelInterface`、`AnimSequence.DataModelInterface`。逐个改成 `null` 后可重建、复读，其他导出保持不变；换成其他非空目标、从新包恢复原引用均拒绝且输出保持原样。能单向清空不算完整往返。该专项不并入逐路径结果。

**浮点负零**：3 个包的 4 条旋转或位移分量在逆改时把浮点负零还原成了正零。普通浮点、曲线键与时序通道沿用原生布局的 `"-0.0"` 表示，以保留符号位。旧数值 0 在字段原值编码时保留原零字节；完整模型与新投影不一致时拒写，需重新导出。4 条真实路径均已单独核对字段和正文的正逆写。

### 哪些操作必须拒绝

- **容器**：字段接口默认不改数量、Map 键、Set 成员或 Optional 有无。`FieldEdit::allow_container_changes` 只请求已实现的结构操作，不允许任意重建复杂元素、删除记录或改图连接。键和成员必须唯一。等长数组内改值、完整记录交换及移除空槽分开判定。
- **标签与引用**：非空引用须能解析到当前包的导入或导出，并满足对应的反射、身份、接口或签名约束。新目标先[准备依赖](offline-imports.md)再改字段。禁止向临时缓存填入虚构对象、把未知函数写入委托、改用隐藏枚举值或跳过对象归属检查。
- **原生数据**：布局选择器须经过对应的联动校验。未知字节、包含 `Bytes` 的原生容器和 `DerivedTailHex` 不得随其他合法修改变动。原生 Map 检查重复键；12,573 个 `MetaData` 中有 634 个含重复空对象占位，保留原片，不能借此修改 `Objects`。错基线、身份歧义、类型不符或模型改动未被消费均拒绝输出。
- **搬移**：基线中 564 个绝对纹理引用涉及 555 包，638 个绝对网格描述涉及 285 包。95 个 UE5 序列化版本 1002 的旧目录没有现代包尾；84 个空目录不额外限制，11 个非空目录默认拒绝重排。三组按包去重为 840，不是 851。需要重排时，同包其他对象也受限。显式选择[载荷重定位](verified-bulk.md)仍须核实全包布局、各段边界和目录，不能根据类名放行。
- **包与载荷**：16,507 包均通过写前布局检查，3,862 个带 `SavedHash` 的包摘要全部匹配。11,802 个现代包尾的文件与内存索引一致，6,730 个本地 `FCompressedBuffer` 均检查头、块表、长度和标识。71 个未压缩块核对内容摘要，同内容写回保持全包字节；6,659 个 Oodle 块未解压，不能据此声称内容验证。6,730 个原标识均在包尾前出现，换新标识全部拒绝，未盲目替换引用。真正更换无引用载荷、外部及虚拟化记录仅有合成测试。
- **保存失败**：包和可选待处理清单分阶段写入，先归档旧包，再发布；不把清单混入包历史。损坏清单、路径冲突、历史目录不可用均应阻止发布。失败时尝试恢复原件，不覆盖冲突文件；不提供并发锁、断电恢复或跨包事务。

## 各领域的证据和边界

下表中的余段数量按实际派发目标合并，可能包括派生类。行、键、连线、控件及参数的改值来自单独的定向试验，不能与前述三组抽查相加。除下一节明确列出的操作外，未在 UE 内验证保存后的业务行为。

| 领域 | 已实测 | 仍受限制的部分 |
|---|---|---|
| 导入缓存 | InterchangeAssetImportData 3,716 个，按版本读取节点类型、属性计数、长度及管线摘要 | 只读，不展开来源路径和缓存原文，不独立重建或重新导入 |
| 材质资源 | Material 1,660、MaterialEditorOnlyData 898、MaterialInstanceEditorOnlyData 3,505，合计 6,063 个余段独编一致；另有 254 处 `TwoSided` 标签改回 | 不改原生资源缓存或重编着色器；标签可改不等于资源可改 |
| 物理与导航 | BodySetup 1,768、SkeletalBodySetup 184、NavCollision 652、PhysicsAsset 14，均独编一致。6 个碰撞禁用表等长改配对并改回 | 前三类缓存只读；配对索引须在范围内、有效且不重复，8 个空表或满表无合格替换 |
| 地形 | LandscapeComponent 和 LandscapeHeightfieldCollisionComponent 各 1,364 个余段独编一致。156 个包中 153 个可追加名称，3 个受同包绝对纹理偏移保护 | 检查相对高度场数据范围，不改草地缓存、高度样本或重建碰撞 |
| 网格 | StaticMesh 877、静态网格描述 1,701、骨骼网格描述 54，合计 2,632 个余段独编一致。877 个静态网格定向验证已初始化材质槽的 UV 密度覆盖开关并改回 | 不重建几何、材质槽身份、源数据或骨骼网格本体；绝对引用禁止移动 |
| 声音 | SoundWave 383 个源数据描述符独编一致（旧式相对 96、包尾 287） | 只验证描述和重排，不替换、解压或播放音频 |
| PCG 数据 | PCGMetadata 660、PCGPolygon2DData 525，独编一致；定向试验包括带孔多边形、非有限双精度值和大表列表示 | 只读。UE5 序列化版本 1017–1018、PCG 24–27；元数据还要求主分支版本不超过 268、无父属性、值类型受支持。单段最多 16 MiB、文本最多 32 MiB |
| 蓝图本体和生成类 | Blueprint 22、BlueprintGeneratedClass 907、Widget 286、Anim 21、DisplayCluster 3，合计 1,239 个只读部分投影；另有 Blueprint 774 个仅 GUID | 保留原片，不独编类、脚本或后缀。类级非空脚本范围只经合成验证 |
| 元数据、引用、材质实例 | MetaData 12,573、ObjectRedirector 883、MaterialInstanceConstant 4,017、SubUVAnimation 2、BlendSpace1D 5 个余段独编一致 | 不能由索引有效推断引用类型正确；不改材质静态排列开关或重建着色器资源 |
| 表、枚举、曲线 | DataTable 32 张（2 空表），定向改 26 个单元格、4 个行名；UserDefinedEnum 357 个，其中 356 个改过显示文本；CurveFloat 48 个仅有 GUID 前缀，42 个改过属性中的键，6 个无键 | 表格行区超过 1 MiB 只提供摘要，可用[分页和单行接口](../include/vsl/ext/ue_asset/table_codec.hpp)；最大样本 119,625 行。不从零重建表，不假设曲线存在独立原生尾部 |
| 蓝图与函数 | EdGraphNode、K2Node_EditablePinBase、K2Node_DynamicCast 合计 370,982 段。7 包 329 节点定向检查默认值与双向断开、重连，445 个导出恢复原字节；Function 7,957 段读取声明、参数、元数据和脚本范围 | [引脚接口](../include/vsl/ext/ue_asset/event_graph.hpp)默认展开结构；全量独编采用 `PinDefaults::Verbatim` 保存默认文本拼写。改连接须走专用双端校验，不编译脚本或改字节码 |
| UMG、材质、实例 | [领域视图](../include/vsl/ext/ue_asset/domain_views.hpp)定向检查 UMG 79/79、Material 854/866、实例 538/538；927 包改首个合格值并复读 | 12 个材质样本因不能完整核对而拒绝。树、槽位、图连接与参数身份是校验依据，不是通用拓扑编辑器 |
| 世界与场景 | World 132、WorldPartition 15、PCGLandscapeCache 23；17 个精确场景类合计 14,669，含 StaticMeshComponent 5,808、StaticMeshActor 5,037、Actor 47 | 另 1 个分区仅 GUID。只验证了空地形缓存，未覆盖涂绘 LOD、场景跨包联动或缓存重建 |
| 动画与特效 | AnimMontage 9、BlendSpace 3、DialogueWave 2、PoseAsset 29；NiagaraDataInterfaceTexture 104、ParticleModuleRequired 31；Dataflow 39 个中 33 个有定长改值试验 | 纹理接口仅空流，粒子模块为未烹饪布局；不重建骨骼、压缩轨道、特效脚本或 Dataflow 拓扑 |
| 纹理与纹理图 | Texture2D 7,936、TextureCube 36、VolumeTexture 21、Texture2DArray 10，共 8,003 个描述符（相对偏移 263、Trailer 7,176、绝对偏移 564）；TG_Pin 30,210 个独编一致 | 另有 TG_Pin 1,380、TG_Node 255 仅 GUID。未重建像素、外置 BulkData、纹理图连接或平台缓存 |

**剩余原生布局缺口**：未注册余段较多的有 Model 和 Polys 各 524、ModelComponent 346、LandscapeTextureMipEdgeOverrideFactory 320、Brush 251、BrushComponent 245、ObjectProperty 203、TextureRenderTarget2D 193、LandscapeMeshProxyComponent 192。另有 NiagaraScript 138、AnimSequence 85、SkeletalMesh 49。即使同类的标签能改或通过 UE 重载，也不能推断这些余段已解码。

## UE 5.8.4 隔离验收

首轮常规 CTest 为 172 项，全部通过。另对 16,507 个包逐一验证五视图的文本与 VSLB：`asset`、`fields`、`raw` 共 99,042 次原值重建字节一致，`resolved`、`package` 共 66,028 次只读拒写，零跳过。1,319 个包有继承诊断（外部依赖未解析 1,306、Niagara 版本未解析 13），1 个包有正文诊断。原包大小、修改时间未变。此项不是实改测试。

[编辑器测试](../../tools/tests/test_editor_roundtrip.py)分别为单字段补丁和模型重建建立全新临时工程，每种模式 9 个对照包和 9 个修改包。各运行三个独立进程：创建原件；离线修改后由 UE 加载、校验、重存；再由新进程加载校验。检查未改字段、对照包、重存时间戳、跨包引用，以及蓝图编译、生成类和类默认对象（CDO）。

| 资产类型 | 两条路径都验证的目标 | 附加检查 |
|---|---|---|
| PhysicalMaterial | `Friction` 0.25 → 0.75 | 单字段路径删除并按反射加回 `Restitution = 0.125` |
| TextureRenderTarget2D | `SizeX` 128 → 256 | 单字段路径只改 `ClearColor.R` 0.25 → 0.75，保留 G/B/A，拒绝未知分量 |
| Material | `TwoSided` true → false | `PhysMaterial` 清空后用单字段和模型两路恢复，均与清空前逐字节相同。另做删除再新增，由 UE 核对引用；补丁与新增均拒绝错误类型 |
| Blueprint | `BlueprintDescription` 从 `Seed` 变长 | `PlayerStartTag` 从 `InitialStart` 改为新名称 `OfflineStart` 或已有名称 `Fixture`，两路将 CDO 的 `Tags` 从 `[Fixture]` 改为 `[InitialStart]` |
| MaterialInstanceConstant | `bOverridePhysMaterial` true → false | 保留父材质引用 |
| DataTable | `ImportKeyField` 从 `Row` 改为 `ExpandedRowKey` | 模型路径同时将首行原生单元格 `MirroredName` 从 `Right` 改为 `Left`，保留行名与邻列 |
| UserDefinedEnum | `EnumDescription` 的文化不变文本从 `Before` 改为 `Expanded enum description` | 保留元数据 |
| ReverbEffect | `DecayTime` 0.5 → 2.25 | `Density` 保持 0.75 |
| SoundMix | `Duration` 3.25 → 6.5 | `FadeOutTime` 保持 0.125 |

每类另有非法修改拒绝检查。19 组写入检查了输出不存在、已有输出、历史归档失败和成功保存时原件与历史的内容，包含 10 组待处理清单检查。模型路径逐包验证未改重建字节一致，`vsl diff` 后按导出的视图应用差量，得到与重建相同的包，旧差量不得覆盖输出。现行命令为 `vsl-ue patch`（正文）或 `vsl-ue patch --view fields`（字段）。这是同一组模型的额外比对，不是第三组 UE 工程。

未验证任意图编辑后编译、渲染、Cooked、IoStore、私有模块、引擎分支或跨版本迁移，也不保证未知余段没有其他偏移依赖。实际使用应先隔离副本，由匹配的编辑器重存并复核 Asset Registry、派生数据及外部引用。

## 复跑

从仓库根目录运行。`UE_ENGINE` 指向安装目录中的 Engine，`UE_BOOTSTRAP` 指向匹配的 [v4 反射快照或分片目录](bootstrap.md)，`UNREAL_EDITOR_CMD` 指向同版编辑器命令行程序。多配置构建请使用 Release 对应的工具路径。常规 CTest 与需要本地引擎的验收独立运行。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DVSL_BUILD_EXTENSIONS=ON -DVSL_BUILD_TESTS=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
cmake --build build --config Release --target test_offline_corpus

out=build/tests/offline-review
mkdir -p "$out"
build/extensions/ue_asset/test_offline_corpus "$UE_BOOTSTRAP" "$UE_ENGINE/Content" "$UE_ENGINE/Plugins" > "$out/corpus.jsonl" &&
python3 -B ue/VerySL/ue_asset/tests/offline_report.py "$out/corpus.jsonl" --out "$out"

probe=build/extensions/ue_asset/test_offline_corpus
"$probe" "$UE_BOOTSTRAP" --asset-view --all "$UE_ENGINE/Content" "$UE_ENGINE/Plugins" > "$out/views.jsonl"
"$probe" "$UE_BOOTSTRAP" --field-paths "$UE_ENGINE/Content" "$UE_ENGINE/Plugins" > "$out/paths.jsonl" &&
"$probe" "$UE_BOOTSTRAP" --asset-paths "$out/paths.jsonl" "$UE_ENGINE/Content" "$UE_ENGINE/Plugins" > "$out/assets.jsonl" &&
python3 -B ue/VerySL/ue_asset/tests/offline_path_report.py "$out/paths.jsonl" --assets "$out/assets.jsonl" --out "$out"

python3 -B ue/VerySL/tools/tests/test_editor_roundtrip.py build/extensions/ue_asset/vsl-ue \
  "$UNREAL_EDITOR_CMD" --mode both --vsl build/vsl --bootstrap "$UE_BOOTSTRAP"
```

[语料程序](../tests/test_offline_corpus.cpp)是显式构建目标，不属于默认 CTest。按参数顺序传入互不重叠的根目录。保持快照、样本和顺序一致才能重现抽样。只在本地保留包含包相对键的中间数据；[统计脚本](../tests/offline_report.py)检查原分层计数、异常与往返结果，输出两张聚合表。若需将编辑器测试纳入 CTest，可在配置时另设 `VSL_UE_EDITOR_CMD` 和 `VSL_UE_EDITOR_BOOTSTRAP`。

[逐路径报告脚本](../tests/offline_path_report.py)输出 `field-report.md`、`classes.csv`（所有导出类）、`fields.csv`（顶层组）和 `field-paths.csv`（成员和独立操作）。不传 `--assets` 时只汇总字段。可把 `operation=value` 且 `status=verified` 的 `Path` 行按源包和导出分片重放，`--assets` 后传入全部结果，脚本会检查签名、实例位置、批次宽度、缺项、重复和异常。`AssetBatch` 为正文一次写入的值数，不是字段层的抽样数。分片边界可能影响是否合并；如需单项复查，使用 `--asset-paths-solo`，保持原快照、输入根和顺序不变。独立专项及历史位置对照见[逐路径写回](offline-path-writes.md)。

可选的 `--single-checks` 接收单改复验结果。按正文中 `batch > 1` 的完整 `signature` 各选至少一条，使用对应的原 `Path` 行重新运行 `--asset-paths`，每个分片的同一包、同一导出仅传一条。报告要求所有合并签名都被复验、位置匹配、每个批次宽度为 1 且通过。`AssetSoloRecheck` 标记复验过的路径，不改变主表的单改和合并划分。
