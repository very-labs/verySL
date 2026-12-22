# UE 资产统一表达架构设计

> 本文描述分期设计。资产分类、继承链路由、声明式 Codec 与差量回写位于 `ue/VerySL/ue_asset`，保持通用内核独立。

---

## 一、设计原则

1. **按数据结构归纳为 6 大表达形态，而非按 UE 类名平铺硬编码**：
   UE 有上百个 `UObject` 子类，但本质数据结构可收敛为 6 类（类+节点图、树+槽位、表达式 DAG、表格/Schema、曲线/时间轴、通用属性袋+原生尾）。
2. **统一 `MountRec` 元数据协议（3 个标准装饰器）**：
   复用 `verySL` 原生统一 `MountRec`，不引入多套注解符号或双表分裂：
   - `#[UeMeta{ guid = "...", pos = [x, y], class = "/Script/..." }]`：身份/布局/类路径等描述性元数据；
   - `#[UeSlot{ ... }]`：树状层级节点挂在父容器上的槽位/附件属性（UMG Slot、BT Decorator/Service、Actor Attach）；
   - `#[UeResidual{ tail_hex = "...", raw_props = [...] }]`：不可建模或未知 `FCustomVersion` 的无损二进制残差。
3. **继承链路由（`ClassOracle`）而非类名/后缀猜测**：
   计划通过独立的业务类型表声明类继承链，结合 `ImportMap` 解析真实 `AssetClassPath` 沿父类链匹配最特化投影器。未知子类降级到 Category 6（`GenericProjector`）。继承数据与 [Bootstrap](ue-asset-bridge.md#bootstrap-与业务隔离) 分开维护。
4. **严格走标准 `vsl::Model` + 卫生门禁**：
   所有投影器产出标准 L0 `vsl::Model`，经由 `vsl::text::print_model()` 输出并受 `check_export_hygiene()`（打印幂等 + 零内部记账键泄漏）门禁约束。
5. **基线差量回写（Baseline Delta Writeback）**：
   绝不从 `.vsl` 文本从零拼装 `.uasset`；始终以原始 `.uasset` 为基线，利用 `vsl::diff_models()` / `vsl::compose::compute_sparse_over()` 锁定脏 Export，未改动 Export 逐字节原样保留。

---

## 二、整体分层架构

```mermaid
flowchart TB
    subgraph IN["输入源 (离线 / 在线双通道统一入口)"]
        UASSET[".uasset / .umap 二进制<br/>(package.cpp + tagged_props.cpp)"]
        LIVE["在线 Editor 反射快照<br/>(可选 UObject/UEdGraph JSON)"]
    end

    subgraph CORE["L1 — 资产事实归一化层 (AssetFactIR)"]
        FACTS["PackageData + ExportFacts<br/>(Name/Import/Export + TaggedProps + CodecTail)"]
        ORACLE["ClassOracle (.vsl Profile 表)<br/>按真实继承链 AssetClassPath 路由"]
    end

    subgraph PROJ["L2 — 6 大形态统一投影层 (AssetProjectionRegistry)"]
        P1["1. GraphProjector<br/>BP / AnimBP / Niagara / RigVM"]
        P2["2. TreeSlotProjector<br/>UMG / BT / World / Skeleton"]
        P3["3. ExprDagProjector<br/>Material / MF / MI / MPC"]
        P4["4. TableSchemaProjector<br/>DataTable / CurveTable / Enum / Struct / BB"]
        P5["5. TimelineProjector<br/>Curve* / LevelSequence / AnimSeq"]
        P6["6. GenericProjector (兜底)<br/>DataAsset / Settings / Mesh / 任意子类"]
    end

    subgraph VSL["L3 — 标准 verySL Model (领域中立内核)"]
        MODEL["规范 .vsl / .vslb<br/>统一 MountRec: #[UeMeta] / #[UeSlot] / #[UeResidual]<br/>支持 ${ref} 值引用求值"]
        TOOLS["vsl_compose / vsl_live / vsl_refactor / vsl_lsp / vsl_vcs"]
    end

    subgraph WB["L4 — 基线差量写回层 (BaselineDeltaWriter)"]
        DIFF["Merkle Diff / SparseOver<br/>(对比原投影 Model vs 编辑后 Model)"]
        PATCH["3 级回写: 原地 POD 补丁 / TaggedProp 重编码 / CodecTail 重编码<br/>未改动 Export 逐字节原样保留"]
    end

    UASSET & LIVE --> FACTS --> ORACLE
    ORACLE --> P1 & P2 & P3 & P4 & P5 & P6
    P1 & P2 & P3 & P4 & P5 & P6 --> MODEL
    MODEL <--> TOOLS
    MODEL --> DIFF --> PATCH --> UASSET
```

---

## 三、6 大资产形态的 `verySL` 规范表达

### 1. 类 + 节点图（Blueprint / AnimBlueprint / Niagara / RigVM）
- **原语映射**：`Entry(Typed)` 表达类/变量/图/节点；`->`（`TailKind::Out`）表达执行流；`<-`（`TailKind::In`）表达数据输入；`<->`（`TailKind::InOut`）表达引用引脚；`${ref}`（`ValueKind::Eval`）表达跨字段/常量值求值引用；`#[UeMeta]` 保存 GUID 与节点坐标。

```vsl
package /Game/Characters/BP_Hero
#[UeMeta{ class = "/Script/Engine.Blueprint" }]
BP_Hero: Character {
    Health: Float = 100.0
    BeginPlay: EventGraph {
        #[UeMeta{ guid = "A1B2...", pos = [0, 0] }]
        Start: K2Event { Then -> Print }
        #[UeMeta{ guid = "C3D4...", pos = [240, 0] }]
        Print: K2Call { Text <- "Hi" }
    }
}
```

### 2. 树状层级 + 槽位（UMG / BehaviorTree / World / Skeleton）
- **原语映射**：嵌套 `Container(Brace)` 表达父子树；`#[UeSlot{...}]` 挂在子节点上表达父容器 Slot（UMG `CanvasPanelSlot`）、BT `Decorator/Service` 或 World `AttachSocket`；WBP 顶部保留类声明、下方承载 `WidgetTree`；World/Prefab 可直接叠加 `verySL::vsl_compose` 多层稀疏覆盖。

```vsl
package /Game/UI/WBP_Hud
RootCanvas: CanvasPanel {
    #[UeSlot{ anchor = [0, 0, 1, 1], offset = [10, 10, 0, 0] }]
    Title: TextBlock { Text = "Play" }
}
```

### 3. 表达式 DAG（Material / MaterialFunction / MaterialInstance / MPC）
- **原语映射**：纯表达式节点 + `<-` 输入连线；`MaterialInstance` 直接采用稀疏覆盖范式（仅记录相对 `Parent` 覆盖的 Scalar/Vector/Texture/StaticSwitch 参数）。

```vsl
package /Game/Materials/MI_Hero
#[UeMeta{ parent = "/Game/Materials/M_Base" }]
MI_Hero: MaterialInstance {
    Scalar { Roughness = 0.35 }
    Texture { BaseColor = "/Game/Textures/T_Hero" }
}
```

### 4. 表格与 Schema 数据（DataTable / CurveTable / UserDefinedEnum / UserDefinedStruct / Blackboard）
- **原语映射**：同构行列表 `Container(Bracket)`，天然兼容 `verySL` 的 `bake_columns` / `PackedSoaTable` / `PackedAoSoaTable` 列式 SIMD 烘焙；每行具备独立稳定键。

```vsl
package /Game/Data/DT_Items
DT_Items: DataTable {
    RowStruct = "/Script/Game.FItemRow"
    Rows = [
        Sword { Damage = 25, Weight = 3.5 }
        Shield { Damage = 5, Weight = 6.0 }
    ]
}
```

### 5. 曲线与时间轴（CurveFloat / CurveVector / CurveLinearColor / LevelSequence / AnimSequence）
- **原语映射**：关键帧记录数组（时间、值、插值模式、切线）+ 嵌套 `Binding -> Track -> Section` 结构块。

```vsl
package /Game/Curves/C_Falloff
C_Falloff: CurveFloat {
    Keys = [
        { t = 0.0, v = 1.0, mode = "Cubic" }
        { t = 1.0, v = 0.0, mode = "Linear" }
    ]
}
```

### 6. 通用属性袋 + 原生二进制尾（DataAsset / Settings / Mesh / Physics / 兜底）
- Tagged Properties 映射为键值对。原生尾部通过 `CodecRegistry` 按结构化 `When` 条件解码。未识别的数据保留原始字节，内部索引与偏移可能仍依赖原包。实现范围见 [UE Asset Bridge](ue-asset-bridge.md)。

```vsl
package /Game/Data/DA_Weapon
#[UeResidual{ tail_hex = "01000000" }]
DA_Weapon: WeaponDataAsset {
    MaxAmmo = 30
    ReloadSec = 1.8
}
```

---

## 四、3 级基线差量写回策略

| 级别 | 触发条件 | 写回机制 | 风险与保真度 |
|---|---|---|---|
| **Level 1：原地 POD 补丁** | 仅修改固定宽度标量/Struct `TaggedProperty` | 直接按 `TaggedProperty::value_offset` 原地覆写字节（已有实现基础） | 零结构变动，100% 字节级保真 |
| **Level 2：TaggedProperty 段重编码** | 修改变长字符串/数组或增删 TaggedProperty | 仅重编码该 Export 的 TaggedProperty 段，原封不动拼接 `remaining_tail` | 仅影响脏 Export，其余 Export 逐字节原样拷贝 |
| **Level 3：CodecTail / 投影逆编码** | 修改 DataTable 行、Curve 关键帧、MI 参数、树拓扑或图节点/连线 | 走声明式 `CodecRegistry` 或对应 Projector 逆编码器重编码脏 Export，并重算 `ExportMap` 偏移表 | 仍以基线包为基础，未改动 Export 保持逐字节不变 |

---

## 五、分期实施路线

1. **Phase 1（骨架 + 兜底 + 表/曲线/MI）**：
   - 新增业务类继承表、`AssetProjectionRegistry`；
   - 落地 `GenericProjector`（类 6）、`TableSchemaProjector`（类 4：DataTable/Enum/Struct）、`TimelineProjector`（类 5：Curve*）、`ExprDagProjector` 的 MI/MPC 子集（类 3）；
   - 复用现有 9 个 `.vsl` 声明式 Codec，打通 Level 1/2 基线差量写回。
2. **Phase 2（树状层级 + 槽位）**：
   - 落地 `TreeSlotProjector`（类 2：UMG WidgetTree + `#[UeSlot]`、BehaviorTree、World/Actor 树），接入 `verySL::vsl_compose` 支持 Level/Prefab 稀疏覆盖。
3. **Phase 3（完整节点图与表达式 DAG）**：
   - 落地 `GraphProjector`（类 1：Blueprint/AnimBP/Niagara）与 `ExprDagProjector` 完整 Material 表达式图，结合 `verySL::vsl_rules` 提供图静态校验与展开能力。
