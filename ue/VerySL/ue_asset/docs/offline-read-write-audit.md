# UE 离线读取与写回：逐类型实测

> **历史基线。** 以下数据、源码行号和缺口对应修复前的版本。当前读写能力、逐类型表、引擎验收和复跑方法见[修复后实测](offline-coverage.md)。

2026-12-28，代码 `4d438e3`，macOS，UE 5.8.4，反射清单 v2。**能打开包、能读对象、能解释字段、能局部修改、能独立重建、能由 UE 重新加载是六个不同结论。** 当前适合离线浏览和有限的原包补丁，不宜对整类资产开放无条件保存。

## 查一个类型

- [类型明细](offline-types.csv)：23,102 行。按完整类路径查具体 Export，不按短名合并。含快照的 9,213 Class、8,089 Struct、3,144 Enum、504 Delegate，以及未直接匹配快照的 784 个导入类路径、1,368 个包内类键。反射中 1,383 个 Class 命中同路径实例，7,830 个没有直接样本。抽象基类也在其中；没有样本不是不支持。57 个原生布局列出声明字节数，不代表已有反向编码。
- [字段明细](offline-fields.csv)：33 种反射属性、598 个实测结构短名、315 种容器签名，逐行列出次数、回退和定长改写抽样。短名可能跨模块重名，不直接拼接到某一个反射路径。三组统计有重叠，不能求和。
- 类型表中的空格位表示没有直接 Export 证据；计数 0 表示本轮未观察到。`Local:` 后是包内类名与相对包键的摘要前缀，不是可持久化的 UE 路径。`ExportClass` 表示导入路径未按原字符串匹配快照，不排除重定向、旧路径或生成类。`直接声明` 仅指内置 Codec 的目标，不含父类派发。

## 实测范围及验证强度

| 层次 | 结果 | 不能推出的结论 |
|---|---:|---|
| 引擎 Content 和 Plugins 递归读取 | 16,375 个 `.uasset`、132 个 `.umap`，全部通过 `read_ue_uasset` | 不涵盖项目私有类型、其他引擎版本、Cooked、IoStore 或外部分片完整性 |
| 3,535 个具体类键，1,570,313 个 Export | 1,495,013 个通过 `read_export_properties`，75,300 个失败 | 已读标签不表示每个值可解释；某主对象成功也不代表它的子对象完整 |
| 6,869,210 个顶层属性 | 322,874 个投影值以 `"hex:` 开头 | 这是回退信号，不是严格失败计数；可能命中字面字符串，也看不到嵌套回退 |
| 按反射派发原生尾部 | 384,870 个解码；4,063 个拒绝；87,902 个未注册且疑似有剩余数据 | 未注册统计排除了看似只有 GUID 前缀的块；空尾、只有前缀和标签失败不能算解码成功 |
| 不修改尾模型，带原片重写 | 384,870 个与输入相同 | [相等时直接复制](../src/codec/codec_runtime.cpp#L735-L751)，不是独立编码测试 |
| 去掉原片调用 `encode_tail` | 1,384 个字节相同且再解码模型相等；其余 383,486 个未编码成功 | 分母仅是已解码尾部；独立编码失败不否定依赖原片的局部修改 |
| 原包内存副本修改 | 12,230 个包中 234,336 个 Export 的布尔值反转成功；761 个类键的 1,652 次变长字符串替换通过 | 仅用本库重读；没有调用 UE 加载、编译、重存或运行验证。没有任何类型获得整包安全写回认证 |

**复查步骤。** 用当前库和内置布局，按 [CLI 加载顺序](../../tools/cli/ue_cli.cpp#L315-L335) 载入反射、图钩子和父类解析。旧 v1 清单不兼容，不能把未加载钩子造成的报错计为布局失败。逐包按 Export 的类引用分组；标签成功后将剩余区交给 `read_export_tail`。对已解码项按声明剥离 GUID 前缀，分别调用 `rewrite_tail` 与 `encode_tail`，比较字节并对独立编码结果复读。字段变更走独立的原包路径，不需要尾部解码成功。

布尔测试每个可选 Export 取首个可改的顶层布尔，在同包批量重排后核对目标 Export、值与未修改 Export 的原始字节。包内类另按包拆分复测。变长测试按类最多取 3 个长度不同的字符串，更新脚本区间，再检查目标值、余段和其他 Export。定长测试按属性种类和结构短名各最多取 10 项，翻转载荷首字节最低位，检查改后字节与重读结果；不代表新值具有业务意义。各轮非同一覆盖集。探针只在构建目录运行，不写源资产。仓库现有 13 项 UE 测试通过，不包含这批临时语料探针。

## 1. 先修标签入口：全部 12 个失败类

| 类 | 失败 / 总数 |
|---|---:|
| RigVMLink | 68,809 / 68,809 |
| InterchangeAssetImportData | 3,252 / 3,876 |
| AssetImportData | 2,012 / 5,564 |
| FbxStaticMeshImportData | 341 / 412 |
| LandscapeHeightmapTextureEdgeFixup | 320 / 320 |
| RigHierarchy | 198 / 198 |
| InterchangeTexture2DFactoryNode | 159 / 159 |
| RigVM | 111 / 111 |
| FbxAnimSequenceImportData | 61 / 83 |
| NNEModelData | 27 / 27 |
| FbxSkeletalMeshImportData | 8 / 21 |
| AbcAssetImportData | 2 / 2 |

这些对象未走到普通尾部派发。先核对各类的脚本起止、前置自定义序列化和版本分支，不能只加尾部声明。`RigVMLink` 单类占失败量约 91%。[inspect](../../tools/cli/ue_cli.cpp#L446-L475) 还会按短名取首项并忽略标签解析返回值；展示层必须区分解码失败与真正空对象。

## 2. 全部 12 个内置尾部目标

按[声明](../profiles/built-in/serialization/codecs/)最终命中目标计，**含子类**，与明细的具体类口径不同。分母是实际交给该布局的次数，不含空尾。独编列只统计完整字节相同。

| 布局 | 解码 / 派发 | 独编 | 读写缺口 |
|---|---:|---:|---|
| EdGraphNode | 355,284 / 355,284 | 0 | 有 Pin 读取、原片默认值修改；无独立 Pin 全量编码 |
| K2Node_EditablePinBase | 14,763 / 14,763 | 0 | 用户引脚也依赖原片，不能据此增删引脚或重连 |
| K2Node_DynamicCast | 935 / 935 | 0 | 含子类和版本条件；同样缺完整 Pin 编码 |
| MetaData | 12,573 / 12,573 | 69 | 12,504 次独编报 NameProperty 需要整数，核对名称显示值与 FName 索引、编号转换 |
| ObjectRedirector | 883 / 883 | 883 | 原值包索引可往返；改目标仍需保证导入表与引用一致 |
| MaterialInstanceConstant | 432 / 4,051 | 432 | 3,619 次拒绝；常见剩余 3 字节、ThinSurfaceOverride 或 SavedCachedData 截断。具体基类仅 168 / 2,350 个 Export 解码，另有 264 个派生类成功 |
| UserDefinedEnum | 0 / 357 | — | 356 次 DisplayNames 截断；先核对真实枚举名表与父类序列化 |
| CurveFloat | 0 / 48 | — | DefaultValue 截断。先查曲线是否已在标签中，不应假设另有一套尾数据 |
| DataTable | 0 / 32 | — | RowData 截断或余字节；仍缺按 RowStruct 解行、行名及单元格写回 |
| BlendSpace1D | 0 / 5 | — | FName 无效；压缩网格测试另注入钩子，不能代替真实布局 |
| SubUVAnimation | 0 / 2 | — | AssetGuid 截断，合成往返不代表实际资产 |
| StringTable | 无样本 | — | [合成样例](../tests/test_ue_asset.cpp#L132-L180) 通过，真实条目、元数据与版本分支待验 |

[图钩子](../src/graph/event_graph.cpp#L168-L194) 注册的是解码和依赖原片的默认值重写。370,982 个图尾独编失败与 12,504 个元数据失败合计恰为 383,486。**不要把原片模式的成功率当作从零构建的能力。**

## 3. 还没有直接布局的类型

与同类离线工具的声明范围逐项对照，以下 10 个目标均未见本仓库直接尾部声明。数字为“未注册余段 / 具体类 Export”，不说明其他工具能完整写回。

| 类型 | 实测 | 需要验证的最小语义 |
|---|---:|---|
| AnimMontage | 9 / 9 | 段、轨道和动画引用 |
| BlendSpace | 3 / 3 | 采样点与网格数据，不能套用一维布局 |
| Dataflow | 39 / 39 | 节点、端口和连接身份 |
| DialogueWave | 2 / 2 | 上下文、声音和本地化映射 |
| NiagaraDataInterfaceTexture | 104 / 104 | 对象引用与参数绑定 |
| ParticleModuleRequired | 31 / 31 | 版本条件与模块参数 |
| PCGLandscapeCache | 23 / 23 | 缓存块、分区与重建策略 |
| PoseAsset | 29 / 29 | 姿态名称、曲线和骨骼映射 |
| World | 132 / 132 | 关卡与跨包对象引用 |
| WorldPartition | 15 / 16 | 分区描述、外部 Actor 和成组保存 |

**其他领域风险。** 余段不一定都是可编辑数据，应先区分有效载荷、派生缓存和填充，再决定保留还是重建。具体计数见类型表。

| 用途 | 已观察到的边界 | 上层不能承诺 |
|---|---|---|
| 蓝图、UMG、动画蓝图 | Blueprint 796 个中 22 个有未注册余段；WidgetBlueprint 184 个、AnimBlueprint 21 个标签可读 | 组件树、Slot、状态机、生成类、CDO 和字节码联动写回。主对象标签成功不覆盖子图 |
| 材质与特效 | Material 1,660、NiagaraSystem 91 个均有未注册余段 | 改表达式后着色器缓存仍有效、改模块后脚本已重编 |
| 图片、声音、字体 | Texture2D 7,936、TextureCube 36、SoundWave 383、Font 46 个均有未注册余段 | 能替换载荷块不等于能重建各平台图像、音频、字体及派生数据 |
| 模型与动画 | StaticMesh 877、SkeletalMesh 49、PhysicsAsset 14、AnimSequence 85 个均有未注册余段 | LOD、蒙皮、碰撞、压缩轨道和 BulkData 一致性 |
| 数据与时序 | UserDefinedStruct 存在不同模块路径；LevelSequence 仅 1 个；BehaviorTree、CurveTable 无同路径直接样本 | 不能按短名合并或由单例推断所有轨道、树和表格可保存 |

## 4. 字段读写边界

以 [TaggedProperty 投影](../src/package/tagged_props.cpp#L356-L584)、[定长白名单](../src/package/tagged_props.cpp#L785-L805)、[载荷编码](../src/package/tagged_props.cpp#L1218-L1300) 为准。下表省略 `Property` 后缀，覆盖字段表全部 33 种。反射种类与磁盘标签并非总是一一对应。

| 属性 | 当前证据与缺口 |
|---|---|
| Bool、Int8、Int、UInt32、UInt64、Float、Double、Byte | 布尔单独验证，其余各 10 次定长通过。Byte 50,405 项仅 289 项有原地标记；名称枚举不能按单字节改 |
| Int16、UInt16、Int64 | 代码有读取和定长路径，本批无对应顶层标签，待真实值验证 |
| Str、Name、Enum | Str 已验变长；Name 与 Enum 有名称编码辅助，未实测已有字段改名、追加名称表和编号保持 |
| Object、WeakObject、Class、SoftClass | Object 可读包索引；WeakObject 有读取分支，后三种未观察同名顶层标签。引用修改需解析目标、补表并验证依赖 |
| Text、SoftObject、LazyObject、Interface、Optional、MulticastInlineDelegate、MulticastSparseDelegate | 本批同名标签全部为 hex 前缀。缺可逆文本历史、软路径、延迟引用、接口、可选值、委托绑定等语义。图 Pin 的专用文本读取不等于通用 Text 支持 |
| Delegate、FieldPath、Utf8Str、AnsiStr | 仅快照见到，未见通用标签值的对应专门读写分支，先确认磁盘表示 |
| Array、Map、Set | 分别 25,426 / 405,433、79,913 / 84,628、4 / 318 个 hex 前缀；已有组装载荷接口，不等于能从展示值重建任意嵌套、键值和删除记录 |
| Struct | 206,577 / 1,791,774 个 hex 前缀；Color、LinearColor、Quat、Rotator、Vector、Vector2D、Vector3f、Vector4、Vector4f 合计 84 次定长探针通过。其他结构逐名见附件；[原生布局接口](../include/vsl/ext/ue_asset/native_layout.hpp) 仅见 decode，不应把反射内存宽度当序列化宽度 |

## 5. 保存路径与修复顺序

1. **先阻止误保存。** [rebuild 与 patch](../../tools/cli/ue_cli.cpp#L1100-L1135) 最后调用紧凑格式 `write_package`，不是原始 UE 包写入器。[模型重建](../src/package/package.cpp#L1778-L1799) 读取 `TailHex`，缺失时可按位置和名称复用基线，不会自动把 `Properties`、`NativeFields` 的编辑写进真实尾部。不得把这个出口当通用资产保存。应要求原包摘要匹配、对象身份唯一、改动逐项被消费；不支持即拒绝。
2. **优先修影响读取的入口。** 先复现 RigVMLink 与导入数据的脚本边界；再处理材质实例、枚举、数据表和曲线。按引擎版本、CustomVersion、基类与派生类建样本；把无尾、未识别、拒绝和已解码分开返回。Web 侧先提供只读和原因。
3. **按字段授予编辑能力。** 使用 [原包 Export 重写](../src/package/package.cpp#L1259-L1369) 或 [原片尾部重写](../src/package/data_block.cpp#L192-L236)。按对象、字段、操作、版本分别标注只读、定长改、变长改、增删、需编辑器重建。优先补 Name、Text、软引用、Map、Struct 与元数据；图先验默认值，再验拓扑。不按类名给整包开写权限。
4. **最后做引擎验收。** 每个支持组合至少要有未修改、合法修改、拒绝修改三组用例。核对其他 Export、引用、偏移、摘要与外部载荷；用同版 UE 在隔离副本上加载、必要时编译、重存再读，比对目标值和未改语义。跨版本、私有模块及没有真实样本的条目继续标为未验。
