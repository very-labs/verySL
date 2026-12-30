# UE Asset Bridge 离线读写与验证

默认导出与重建见[资产正文与继承](ue-asset-representation-architecture.md)。需要用局部步骤编辑二进制包时，先看[资产计划与验收](asset-plans.md)和[序列化原子](codec-atoms.md)。另见[逐类型实测](offline-coverage.md)和[使用示例](../README.md)。

## 已实现的读取链路

UE Asset Bridge 是 UE 包格式与 verySL Model 之间的中间层名称。目前由 Package Reader、Tagged Properties、CodecRegistry 和导出器协作实现，尚未引入同名统一 API。

1. **物理布局**。独立读取编辑器包的摘要、名称表、导入导出表和序列化数据。分别记录 UE4、UE5、Licensee、CustomVersion、Flags、保存及兼容引擎版本。保存记录缺失时保留未知。安装版本不能替代逐包记录，分支与 CL 也无法认证来源。
2. **对象与字段**。导入类优先匹配完整目标，其次是显式注册的短名。本包类从正索引解析。提供匹配的 `--bootstrap` 时可沿反射继承链查找；`ExactClassOnly = true` 禁止把该布局用于派生类。`Prefix` 缺省为 `UObjectGuid`，没有该前缀的布局显式指定 `None`。直接调用 `decode_tail` 时传入去掉前缀的负载。
3. **资产正文**。默认 `export` 用冒号写明父类、类型或原型，按所属对象嵌套，按真实字段类型解析引用。布局完整消费后，可显示的原生字段和 `decode_vsl` 结构化结果直接进入对象。隐藏 `Bytes`、含字节块的容器和只返回原始字符串的 Hook。布局拒绝或缺失时保留已读出的属性，不猜测余段。
4. **语义边界**。只把实际序列化的值视为文件事实。默认值可能来自 CDO、继承、构造逻辑或项目配置。缺少证据时保留未知。包表及字段视图中，`#[Prop]` 的 `opaque` 标识值整体回退，`opaqueChildren` 标识含未展开子值，`typeFromReflection` 标识旧标签的类型由反射补全。此标记不决定写权限；有对应宿主和声明、完整解码且保持原布局的字段才可能通过[受检写回](offline-path-writes.md)。不要根据字符串外观判断是否回退。

### 序列化上下文与诊断

宿主调用 `export_package_to_model` 获取未绑定的对象正文，调用 `export_package_tables` 查看原包表和版本。两者和 `export_ue_edit_model` 都可传入 `SerializationContext`，每次调用重置结果，默认按原导出表索引保留对象字节、属性错误和尾部解码结果。只需正文诊断时设置 `keep_exports = false`，避免复制对象字节。`diagnostics` 另记父函数冲突、未解码引脚、缺失端点等问题；命令行把这些提示写入标准错误，不混入正文。

`asset` 和 `resolved` 的 `using` 按包路径去重排序，顶层对象按原名排序；两者都不改变包内索引。正文中的短名不能靠 `using` 的先后顺序消除歧义。查原始 `Import` 条目和 `OuterIndex` 用 `--view package`。

| `export` 参数 | 视图与用途 | 写回限制 |
|---|---|---|
| 默认或 `--view asset` | 按原名展示对象、关系、引脚连线与实际值 | 绑定原包，按[逐路径规则](offline-path-writes.md)改值；保留对象身份、类型元信息、类继承与连线 |
| `--view resolved` | [沿默认对象和原型查看生效值](ue-asset-representation-architecture.md#需要计算继承值时)，按需用 `--mount /Root=Content` 指定依赖目录 | 只读，不带原包写绑定，不能作为重建或差量输入 |
| `--view package` | 原有包表、版本、标签和可展示的 `NativeFields` | 只读，不接受为重建输入 |
| `--view fields` | `Fields`，显示 `Properties` 和已解码的 `NativeFields`，含专用布局的输出 | 仅改已有、可逆且通过校验的字段；特殊导出、摘要及不透明数据不是可编辑值 |
| `--view raw` | `Raw`，保留完整 `TailHex` | 仅允许可解码的定长属性等长变化，不能替换原生尾部、前缀、头部或未知区 |
| `--view diagnostic` | 诊断。成功显示 `DecodedTail`、`Schema`、`RawHex`，未解码的余段保留 `ObjectTailHex`，拒绝附 `TailError`，无标准标签时保留 `TailHex` | 无原包绑定，不能保存。只加 `--codecs` 不会切换为诊断 |
| `--view enum` | 从匹配的用户枚举资产提取反射声明 | 用作反射层，不是可重建资产 |

### 原包写回

结构化编辑用 `apply-offline`，输入是局部步骤计划，不是导出视图。它从 `--base` 或[归档基线](baseline.md)读取独立 `.uasset`，可在受支持的布局中组合属性、已有对象、图连线和原生字段编辑，完成复读后只写一个新文件。`plan` 输出的 JSON 交给编辑器插件，不是离线写包的中间格式。具体差异见[支持矩阵](asset-plans.md#两条执行路径的区别)。

三种可重建视图使用 [export_ue_edit_model 和 rewrite_ue_edit_model](../include/vsl/ext/ue_asset/package_edit.hpp)。原件全部字节的 `SourceBlake3` 独立于包内 `SavedHash`。正文只在包头记录这个摘要；`Fields` 与 `Raw` 在包摘要中另有 `EditMode`。`rebuild` 必须指定 `--base`。`export` 和 `patch` 都默认选 `asset`；使用 `fields` 或 `raw` 时两端都指定同一 `--view`。导出和写回使用相同的包路径、反射及布局配置。见[命令示例](../README.md#editing-an-existing-package)。

写回先按原包生成基线，只对变动的 Export 编码。不尝试旧正文的类型拼写或排序；差量须同时匹配基线与目标哈希。字段模式按原标签和布局校验；原生字段交给 `rewrite_tail`，未改的片段尽量原样保留。候选包复读并按原绑定重投影，与请求模型结构不相等即拒绝，不能把未处理的修改静默丢弃。没有编辑时直接返回原字节。不得将紧凑格式测试包的 `write_package` 或底层字节拼接函数当作真实 UE 的编辑入口。

单字段路径使用 `patch-prop`，按从零开始的 Export 索引或唯一名称选对象。`--ordinal` 指定从零开始的顶层标签序号，仍须匹配属性名及所给的静态下标 `--array-index`。`--type vsl` 输入结构化值；`--allow-container-changes` 显式请求支持的容器操作。`--type layout` 要求匹配反射、现代原生标签、完整 CoreUObject 类型及相同宽度。`add-prop` 需反射声明和受支持的标量，`rm-prop` 要求标签唯一且可删除。决定余段布局的属性、跳过值、不透明值、反射补全及含回退子值的标签不得直接删除。

`--type obj` 的值是有符号包索引，和 `--export` 编号不同。0 表示请求清空，负数指向已有导入，正数指向已有导出。非空目标需核对声明、静态下标、模块及类继承。嵌套硬引用还要定位到准确的成员声明，接口、类对象和弱引用分别校验。现有引用能复读，不证明跨包依赖和生成类可以自动维护。

通过 [写前布局检查](../src/package/package.cpp) 后才能实际改动包。检查导出区间、脚本范围、已有 `SavedHash`、包尾与目录以及本地载荷头。重排前另核纹理、网格、地形、物理和声音描述符。旧式非空目录只原位保留。现代包尾的外部偏移属于其他文件，不能跟随本包移动。[载荷接口](../include/vsl/ext/ue_asset/payload_index.hpp)只在本包读取本地块；若旧标识出现在包尾前，不允许换标识，不能靠扫描替换来修复引用。

单字段命令可传 `--dirty-manifest`，与输出包一起暂存和发布；`--history-dir` 只归档旧包。路径冲突、清单损坏或历史归档失败均阻止发布。失败时尝试恢复原件，遇到冲突不覆盖新文件。要求单写者，不能视为掉电事务。仅在隔离副本上操作，由匹配的编辑器加载、重存并复核索引与派生数据。

## 结构化布局与迁移

统一使用 verySL 的枚举、节点和数值。注册时把声明转为递归布局和条件记录。二进制读取直接遍历记录。名称、GUID、类路径和 Hook ID 是数据，可以继续使用字符串。新增扩展同样遵守这一约束，避免在字符串中嵌入类型、谓词或操作脚本。

### Bootstrap 与业务隔离

`profiles/built-in/bootstrap/` 只存放引导类型定义。[包模型](../profiles/built-in/bootstrap/ue_base.vsl)、[反射快照](../profiles/built-in/bootstrap/ue_reflection.vsl) 和 [Codec 元类型](../profiles/built-in/bootstrap/ue_codec.vsl) 由 UE 扩展按清单加载到独立索引。宿主业务 Profile 可以同时拥有自己的 `UEPackage`、`CodecSchema` 等同名类型。需要查询引导定义的调用方使用 `UeAssetExtension::bootstrap_profile()`。业务节点仍由宿主处理。

| 目录 | 内容与加载边界 |
|---|---|
| `profiles/built-in/bootstrap/` | 仅放元类型、装饰器和 Trait。业务 Codec 禁止声明 `/ue/bootstrap` 及其子包 |
| `profiles/built-in/serialization/codecs/` | 可组合的序列化原子与具体资产布局。只向 `CodecRegistry` 注册。CLI 的 `--codecs` 指向此目录或项目专用布局目录 |
| `profiles/built-in/nodes/` | 图节点和业务绑定，进入宿主业务 Profile |
| `profiles/built-in/serialization/versions/`、`profiles/built-in/serialization/generated/` | 手工维护的版本常量和生成的版本数据，独立于引导加载 |

### UE 身份和内置目录

`profiles/built-in/` 表示随扩展发布的文件。目录名不会写入 UE 对象路径。只要 UE 有原生身份，反射类、结构体、枚举、资产和字段均沿用 UE 的路径和拼写。原生类例如 `/Script/CoreUObject.MetaData`、`/Script/Engine.DataTable`，项目模块例如 `/Script/Example.Item`。资产沿用实际挂载点和对象名，例如 `/Game/Items/BP_Item.BP_Item_C`。不要把项目插件统一改写到 `/Game`。本包导出类当前只从正索引取得对象名，缺少包路径时不拼造完整路径。

`/ue/bootstrap/codec` 描述扩展自身元类型，`/ue/codecs/metadata` 描述读布局。两者均不代表 UE 反射类。内置布局只以完整 `TargetClass` 注册。项目仍可显式声明短名作为通用回退，可能匹配多个模块，建议优先使用完整路径。

**迁移**。将原 `profiles/` 下的自带目录移至 `profiles/built-in/`。宿主构造参数仍指向 `profiles/`，CLI 改指 `profiles/built-in/serialization/codecs/`。旧 `/ue/core`、`/ue/codec` 引用分别改为 `/ue/bootstrap/core`、`/ue/bootstrap/codec`。宿主通过扩展的独立索引查询引导类型。直接调用 `find_for_class`、`decode_tail`、`encode_tail` 查询内置布局时传完整路径。扫描报告中的内置目标同步显示完整路径。

### 布局扩展与替换

当前每个类只支持一种尾部布局，完整 UE 目标路径即可标识替换对象。CLI 与宿主使用同一加载器。各目录递归排序读取，仅允许放布局文件。按下表顺序整批校验并发布，命令行参数位置不改变层级。任意文件失败时保留原注册表。

| 层 | CLI | 宿主 `codec_directories` | 冲突规则 |
|---|---|---|---|
| 内置与新增 | `--codecs`；扫描、解码导出、字段重建和需要布局的离线计划未传时使用内置目录 | `additions`，宿主另自动挂载内置布局 | 项目可新增类，同一目标重复即报错 |
| 引擎分支 | `--fork-codecs` | `fork_overrides` | 只能整份替换已存在的完整目标 |
| 项目 | `--override-codecs` | `project_overrides` | 在分支之后整份替换，同层重复即报错 |

```sh
build/extensions/ue_asset/vsl-ue scan "$UE_CONTENT" \
  --codecs ue/VerySL/ue_asset/profiles/built-in/serialization/codecs \
  --codecs "$PROJECT_READERS" \
  --fork-codecs "$FORK_OVERRIDES" \
  --override-codecs "$PROJECT_OVERRIDES"
```

未使用的层可省略。项目新增布局与替换布局分别挂载，避免因文件顺序意外覆盖。覆盖不会合并旧字段，也不会改写内置文件。参见[分层测试](../tests/test_ue_asset.cpp)和[项目替换样例](../tests/fixtures/codecs/project/item.vsl)。

**后续规划**。引擎事实表需要单独设计按字段合并、整组替换和引擎版本溯源。若后续一个类支持多个序列化阶段，再将阶段纳入注册键。当前覆盖只作用于 Codec，不影响引导类型、节点和版本数据。

### UE 命名空间与作用域

UE 扩展沿用 `package /ue/...`。布局类型归属 `/ue/bootstrap/codec`，项目仍用自己的 `package`。不占用普通标识符 `UE`，不向 verySL 核心注入全局名字。以下规则只适用于 `CodecRegistry` 独立加载的声明。普通文档仍遵循 [verySL 引用规则](../../../../docs/spec.md)。

| 场景 | 解析规则 |
|---|---|
| 没有 `using` 或只导入 `/ue/bootstrap/codec` | 在对应类型位置允许 `CodecAtom`、`CodecSchema` 和 `CodecField` 简写 |
| 文件内同名根声明 | 该短名被遮蔽，包括后置声明。用 `/ue/bootstrap/codec/` 前缀限定类型 |
| 布局体内有名为 `CodecField` 的成员 | 只影响所在布局的字段类型简写，不影响兄弟布局 |
| 导入其他包 | 独立加载器无法查询其他包导出表，要求类型写绝对路径，避免导入顺序决定结果 |
| 原子引用 | 同包使用短名，跨包使用绝对路径。按层收集后展开，不从 `using` 猜测原子；覆盖层可引用已加载原子但不能改写其定义 |
| `Wire` 槽位 | `.NameProperty` 只从 `CodecWire` 取枚举成员，也可写 `/ue/bootstrap/codec/CodecWire.NameProperty`。普通同名字段不参与枚举查找。裸名、祖先路径和其他包的枚举均拒绝 |
| 扩展边界 | 每份文本独立作用域，不继承其他文件的导入。限定名只解决声明引用，重复 `TargetClass` 仍拒绝注册 |

混合包示例中，字段名和枚举值可以相同。`TargetClass` 是 UE 对象路径，独立于 verySL 包路径。

```vsl
package /project/readers
using /ue/bootstrap/codec
using /project/types

ItemTail : /ue/bootstrap/codec/CodecSchema {
    TargetClass = "/Script/Example.Item"
    NameProperty : /ue/bootstrap/codec/CodecField { Wire = /ue/bootstrap/codec/CodecWire.IntProperty }
    Label : /ue/bootstrap/codec/CodecField { Wire = .NameProperty }
}
```

未来接入工作区解析器时，按解析得到的包和声明身份识别类型。保留绝对路径作为稳定引用。独立加载器当前不解析外部包内容，也不支持任意 `UE.X` 别名。

### Wire 命名原则

UE 标识符采用反射系统实际给出的名称和大小写。类和结构体取反射对象名，属性取属性类名，字段保留原名。保留反射名自带的前缀，例如枚举名中的 E。不要根据 C++ 名称机械增删首字母。类路径仍使用包中记录的完整路径，如 `/Script/Engine.Blueprint`。

| 来源 | 当前 Wire 枚举 | 迁移前 |
|---|---|---|
| 属性类 | `.NameProperty`、`.StrProperty` | `fname_idx`、`fstring` |
| 属性类 | `.IntProperty`、`.ByteProperty`、`.FloatProperty` | `int32`、`uint8`、`float` |
| 容器属性类 | `.ArrayProperty`、`.MapProperty` | `array`、`map` |
| 连续成员 | `.Record` | 无 |
| 脚本结构体 | `.Guid` | `fguid` |
| Bridge 专用布局 | `.PackageIndex`、`.Bool32`、`.Bytes`、`.Custom` | `package_idx`、`bool32`、`bytes`、`custom` |

`Wire` 是原生尾部的布局选择器。借用属性类名只说明值的种类，不会额外读属性标签，也不会自动套用反射属性的容器差量序列化。`NameProperty` 消费名称索引和实例编号。`PackageIndex` 表示有符号 32 位包索引，零为空，负数指向 Import，正数指向 Export。`Bool32` 固定读取四字节，不能由反射布尔类型推断宽度。

当前声明只接受[元类型表](../profiles/built-in/bootstrap/ue_codec.vsl)列出的拼写。旧布局名需迁移。自定义 Hook ID、类路径、版本名是数据，保持原值。

### 当前可用声明

```vsl
package /example/bridge
Example : CodecSchema {
    TargetClass = "/Script/Example.Inventory"
    Groups : CodecField {
        Wire = .MapProperty
        Key { Wire = .NameProperty }
        Value {
            Wire = .ArrayProperty
            Element { Wire = .PackageIndex }
        }
        When { MinUE5 = 1008, Custom = "EditorObject", MinCustom = 3 }
    }
}
```

| 声明 | 加载时检查 |
|---|---|
| `ExactClassOnly` | 布尔值。设为 `true` 时只允许直接命中该目标，不与派生类共享 |
| `Layout` | `CodecField` 引用一个 `CodecAtom`，与内联 `Wire` 互斥 |
| `PlanWritable` | 仅限 `CodecField` 的布尔值，默认关闭。开启后 `NativeSet` 仍要通过[路径及身份校验](codec-atoms.md#从计划选中一个子值) |
| 标量 | `Wire` 必须是已知枚举，禁止容器成员和 `CustomOp` |
| `.Record` | `Members` 非空且名称唯一，按声明顺序连续排列，不增补标签、长度或对齐 |
| `.ArrayProperty` | 必须且只能有一个 `Element` 布局 |
| `.MapProperty` | 必须同时有 `Key` 和 `Value`，键为标量，成员顺序任意 |
| `.Custom` | 仅允许字段顶层，必须有非空 `CustomOp`。实际 Hook 在调用时查找 |
| `When` | 仅允许字段顶层，非空，全部条件同时满足才读取 |
| `MinUE4`、`MinUE5`、`MinLegacy` | 32 位有符号整数下界，只有 Legacy 可为负 |
| `AnyFlags`、`NoFlags` | 非零 32 位无符号掩码。前者至少一位命中，后者所有位均不能命中 |
| `Custom`、`MinCustom`、`BeforeCustom` | 名称或 GUID 搭配至少一个非负版本界限，下界含、上界不含。缺失按 -1 判断，因此仅有上界时也可命中 |
| `HasCustom`、`MissingCustom` | 检查版本项存在或缺失，同名条件不可矛盾 |

每个布局最多八层容器。字段顺序决定读序。重复成员、错误参数、重复目标和无效条件使加载失败，同一份文本不会部分注册。配置目录可重复传入 `--codecs`，各目录内递归排序加载。参考[元数据布局](../profiles/built-in/serialization/codecs/metadata.vsl)、[数组和 Hook](../profiles/built-in/serialization/codecs/blend_space_1d.vsl)、[注册校验测试](../tests/test_ue_asset.cpp)。

**迁移会影响项目自定义声明**。带引号的 Wire 改为枚举。旧 ElemWire 改为 Element 子节点。旧字符串映射改用两个 `.StrProperty` 子布局。旧 When 字符串改为条件节点。当前结构化条件只覆盖表列出的组合，旧式或运算、任意比较等没有自动迁移，加载时明确拒绝。新增条件应先扩展元类型、注册校验、执行逻辑与测试，再更新声明。

## 真实样本基线

[全量实测和复跑方法](offline-coverage.md)覆盖 UE 5.8.4 安装目录的 Content 与 Plugins，共 16,507 个编辑器包。用[类型表](offline-coverage-types.csv)区分直接声明、实测派发和原包改值，用[字段表](offline-coverage-fields.csv)核对真实签名、回退、原值编码及分层实际改值。三组离线实改去重后覆盖 12,275 个包、236,768 个导出；成功批次均逆改还原。历史只扫 Content 的结果包含仅有 GUID 前缀的对象，不能直接比较未注册计数。

`read_export_tail` 区分 `Empty`、`GuidOnly`、`Unregistered`、`Rejected`、`Decoded`。注册布局且消费全部字节不代表可以改值。实测 `CurveFloat` 的曲线键在属性内，余段只有 GUID 前缀，不再注册虚构的曲线尾部。`scan` 的 `fixed-width` 表示宽度匹配，不是写权限；反射只读、整体回退和含回退子值分别计数。

## 项目索引与更新

`AssetIndex::refresh` 每次接收完整挂载集合，遍历 `.uasset` 与 `.umap`，跳过符号链接。文件路径、大小和修改时间均未变化时复用内存记录，返回解析、复用和删除数量。恢复旧时间戳或同大小覆盖时传 `force=true`。重复根、包名冲突、导出身份冲突、读取或包解析失败保留旧索引。单次 CLI 调用从头构建，常驻进程可重复刷新，亦可用 `put` 和 `erase` 更新单包。只保存索引记录，原始包字节在提取后释放。

`owner` 返回对象实际所在包，支持外部对象的 Outer 指向地图。`AssetGraph` 固定构造时的索引快照，反向表与原记录共享引用。`edges` 的指针依赖图的生命期，刷新后请重新构造图。详见[查询示例](../../README.md#项目依赖查询)。

当前提取导入表、软对象路径表、Class、Super、Outer、Template、重定向、可识别的对象属性和对象数组。属性块读取失败保留表级证据。任意嵌套容器、原生负载、序列化前置关系、可搜索名称和 Asset Manager 管理关系仍可能缺失。不能仅凭无反向边判定资产可安全删除。

## 后续计划与验收条件

| 阶段 | 交付与验收 |
|---|---|
| B1 扩展注册 | 在已有读取注册表上区分读取、保留未知、解析依赖、投影等能力。按模块、版本和适用范围发现冲突，明确诊断未知与不适用 |
| B2 类型与对象身份 | ClassOracle 从本包 SuperIndex、项目索引、可选外部声明查询继承，返回是、否、未知。反射层支持有界父类查找，涉及精确布局的类禁止派生复用。旧标签的类型补全只读 |
| B3 资产依赖 | 已实现多根索引、引用来源、正反查询、闭包、循环、缺包与重定向。后续扩展更多引用来源并与编辑器交叉验证 |
| B4 读取扩展 | 已区分标签、特殊入口、仅 GUID 和实际负载。继续依据未识别的结构签名和余段增加布局 |
| B5 领域投影 | 已验证部分 Blueprint 引脚、UMG 树、Material 连接与参数写回。拓扑需专用步骤，生成类与派生数据不能按普通字段联动写入 |
| B6 交叉验证 | 已在 UE 5.8.4 隔离工程复验 9 类的指定字段，含补丁、重建、重存和新进程复读；其他版本、分支和领域语义仍需专项验证 |
| B7 离线写入 | 已支持原包基线重写、字段补丁、组合计划和原生字段路径写入。7 类 8 组计划结果通过独立 UE 只读复核。读取成功不授予整类保存能力 |

依赖图应区分硬引用、软路径、类与父类、模板、Outer、序列化前置关系、可搜索名称和管理关系。管理关系可能依赖 Asset Manager 的外部配置。缺少证据时保持未解析状态，查询结果需说明已索引范围。

离线写回不提供无基线新建、版本迁移或跨包事务。涉及外部 BulkData、未知区域中的偏移、注册表、生成类和 CDO 时需要专门核验。检测到不允许搬移的绝对偏移或旧目录时，即使只改同包的另一个对象，也会拒绝需要重排的操作。仅为[已验证的载荷布局](verified-bulk.md)提供显式重定位选项；[引用准备](offline-imports.md)也有独立的版本和类型限制。

基础读取无需额外工具或引擎导出。
