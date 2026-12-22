# 运行时内存绑定与单向组合同步（`vsl_bind`）

`verySL::vsl_bind` 是引擎无关的 C++20 静态库，采用**细粒度单向原语 + 显式组合双向**的架构，在运行时将宿主内存对象（离散 AoS、连续 AoS、SoA / ECS Chunk）与 verySL 增量层对接。核心层零引擎依赖，不反向依赖任何游戏引擎、反射系统、GC 或网络库；所有外部接入通过可插拔扩展点完成。

## 架构分层

- **共享布局元数据（[layout.hpp](../src/bind/include/vsl/bind/layout.hpp)）**：
  - `TypeLayout`（面向离散对象与嵌套结构）：编译期自动拆分为 `pull_fields`（仅 `MemoryToVsl` 字段，紧凑分配 `shadow_offset`）与 `push_fields`（仅 `VslToMemory` 字段）。纯 `VslToMemory` 布局的 `shadow_bytes() == 0`。
  - `ColumnLayout`（面向连续 AoS、SoA 与 ECS Chunk）：编译期同样拆分 `pull_columns` 与 `push_columns`，支持自定义 `ColumnCodec`。
- **单向原语 1：`MemorySource`（[source.hpp](../src/bind/include/vsl/bind/source.hpp)，纯 `Memory → VSL`）**：
  - 接收只读 `const void*` 与 `ConstChunkView`，零写入路径、零 Hook 表，适合只读采集、Telemetry、权威端状态复制与多线程分片扫描。
- **单向原语 2：`MemorySink`（[sink.hpp](../src/bind/include/vsl/bind/sink.hpp)，纯 `VSL → Memory`）**：
  - **零 Shadow 分配、零 Watch 调度**，专职配置热更、编辑器调参与远端下发写回。
- **双向组合层：`SyncBridge`（[bridge.hpp](../src/bind/include/vsl/bind/bridge.hpp)）**：
  - 内部组合 `MemorySource` + `MemorySink` + 自动回环屏障（`EchoHooks` + `is_applying()`）。纯单向对象或布局只注册到对应那一侧，零冗余开销；双向对象在 `Sink` 写入后自动刷新 `Source` 影子并屏蔽外部脏标回环。
- **配套组件**：
  - `SyncBatch` / `BatchDispatcher`（[batch.hpp](../src/bind/include/vsl/bind/batch.hpp)）：跨多次采集/多包下发的操作合批去重与外部中间件扩展管线。
  - `KeyedListTracker`（[keyed_list.hpp](../src/bind/include/vsl/bind/keyed_list.hpp)）：元素级稀疏动态列表增量。
  - `live_bridge`（[live_bridge.hpp](../src/bind/include/vsl/bind/live_bridge.hpp)）：可选的 `vsl_compose` / `vsl_live` 双向桥接。

## 单向原语细节

### 1. `MemorySource`（`Memory → VSL`）

- **离散 AoS 对象**：
  - **Shadow Slab Pool + Hot/Cold 拆分**：按 `TypeLayout` 分池管理连续影子内存，分离热扫描元数据与冷配置，提升大对象集合的缓存局部性。
  - **Dense Slot + 64 位位图调度**：使用 `active_bits_`、`dirty_bits_`、`watch_bits_`、`scanned_bits_` 按词扫描，热路径无临时哈希表分配。
  - **嵌套与整块跳过**：`add_nested` 编译期扁平展开偏移；`add_nested_ptr` 编组为 `SubObjectSpan`，每帧仅解引用一次，空指针或 `VersionFn` 未变时整块跳过。
  - **休眠、退避与优先级**：支持 `auto_dormant_after_idle_polls` 自动休眠、`max_backoff_ticks` 指数退避、`SchedulePolicy::RoundRobin` 与 `SchedulePolicy::Priority` 积分防饿死调度、`FieldFlags`（`InitialOnly` / `NoPoll`）、动态 `GroupId` 与多 `Observer` 扇出。
- **连续 AoS / SoA / ECS Chunk（`poll_chunk`）**：
  - 传入临时 `ConstChunkView { chunk_id, entity_ids, columns[], row_count, chunk_version }`，**不跨帧持有裸数组指针**，天然安全应对 ECS Archetype 迁移与 swap-remove。
  - `chunk_version` 未变时 O(1) 跳过整块实体。
  - 当 `stride == field_element_size(kind)`（纯 SoA 列）时直通 `hal/` SIMD 批量列比对（NEON / AVX2 / SSE2 + 标量回退，支持 `BitExact` 与浮点 `Epsilon`）；`stride > elem_size` 时自动走连续 AoS 步长路径；非 POD 列走 `ShadowDigest`（长度 + `xxh3_64`）或自定义 `ColumnCodec`。

### 2. `MemorySink`（`VSL → Memory`）

- **Write-Only 快路径**：当目标字段未注册 `on_pre_apply` / `on_field_changed` 且 `record_inverse == false` 时，跳过旧值读取直接覆盖写内存。
- **5 阶段后处理管线**：`on_pre_apply`（校验/拒绝/就地改写）→ 写内存 + `EchoHooks` 回调 → `on_field_changed` / `on_prefix_changed`（嵌套前缀汇总）→ `on_object_synced`（单对象携带 `ChangeMask` 汇总）→ `on_commit`。
- **派生修改、具名动作与逆向回滚**：通过 `ApplyContext` 调用 `sync_shadow_field`（不回推）、`mark_derived_dirty`（受 `max_cascade_depth` 保护回推）与 `invoke_action`；开启 `ApplyOptions::record_inverse` 可生成 `ApplyReport::inverse_diff` 一键撤销。
- **SoA / ECS 批量写回（`apply_chunk`）**：按列批量写回 `MutableChunkView`，支持 `record_inverse`，写完后触发一次 Chunk 级回调 `on_chunk_synced`。

## 外部扩展点设计

外部引擎适配层（如 UE 运行时模块、ECS 框架适配器、自定义脚本/网络传输层）单向依赖 `verySL::vsl_bind`，通过以下扩展点接入：

| 扩展点 | 位置 | 用途 |
|---|---|---|
| `FieldCodec` / `ColumnCodec` | [layout.hpp](../src/bind/include/vsl/bind/layout.hpp) | 接入引擎容器与反射属性（`FString`、`FName`、`TArray`、ECS 自定义 Fragment） |
| `PtrResolverFn` / `VersionFn` | [layout.hpp](../src/bind/include/vsl/bind/layout.hpp) | 嵌套子对象指针解析与版本号整块跳过 |
| `ConstInstanceResolverFn` / `InstanceResolverFn` | [source.hpp](../src/bind/include/vsl/bind/source.hpp)、[sink.hpp](../src/bind/include/vsl/bind/sink.hpp) | 封装引擎弱引用（如 `TWeakObjectPtr`），销毁后返回 `nullptr` 安全跳过 |
| `SourceFilterFn` / `SinkFilterFn` / `GroupId` / `ObserverConfig` | [source.hpp](../src/bind/include/vsl/bind/source.hpp)、[sink.hpp](../src/bind/include/vsl/bind/sink.hpp) | 接入空间分区、网络相关性过滤与多端分发视角 |
| `EchoHooks` | [sink.hpp](../src/bind/include/vsl/bind/sink.hpp) | 将单向 `MemorySink` 接入自定义回环协调器或主线程命令队列 |
| `SyncBatch` / `FieldMergeFn` / `BatchExtension` | [batch.hpp](../src/bind/include/vsl/bind/batch.hpp) | 多帧/多包操作合批去重、自定义冲突合并策略、刷出前拦截与多消费端扇出 |
| `register_action` / 5 阶段 Hook / `on_chunk_synced` | [sink.hpp](../src/bind/include/vsl/bind/sink.hpp) | 桥接 `UFunction`、Blueprint Delegate、渲染状态刷新与编辑器撤销 |
| `SyncDiff`（纯数据结构） | [types.hpp](../src/bind/include/vsl/bind/types.hpp) | 独立于传输协议，可直接接入 `vsl_live` 或任意外部 RPC / IPC |

## 验证与基准

验证覆盖见 [test_bind.cpp](../tests/cpp/test_bind.cpp)（CTest 目标 `vsl_bind`）：
- 纯 `VslToMemory` 零 Shadow 分配与 Write-Only 快路径验证；
- 独立 `MemorySource` 的 Slab 池化、`SubObjectSpan` 单次解引用与版本号整块跳过；
- `SyncBridge` 5 阶段后处理、防回环、派生修改、具名动作与 `inverse_diff` 逆向回滚；
- 自动休眠、指数退避、`SchedulePolicy::Priority`、`FieldFlags`、动态 `GroupId` 与多 Observer 扇出；
- SoA / ECS `ChunkView` SIMD 列 Diff、`chunk_version` O(1) 快跳、批量写回与 Chunk 级回调；
- 连续 AoS 步长列 + 自定义 `ColumnCodec` 扩展；
- `KeyedListTracker` 容器快跳与元素级三回调；
- 单向 `MemorySource` → `vsl::live::Publisher` / `Replica` → `MemorySink` 端到端同步。

Release（`-O3`，ARM64）实测基准（`./build-release/test_bind --bench`）：
- **AoS Shadow Watch**（1,000 对象 × 11 嵌套/指针/字符串/容器字段）：`0.141 ms/tick`
- **AoS Push Dirty**（1,000 对象池中 1 脏对象）：`0.0002 ms/tick`
- **SoA SIMD Chunk**（10,000 实体 × 4 列，含 3 列 `f32` Epsilon + 1 列 `i32` Exact）：**`0.0078 ms/tick`**（约 `0.78 ns/实体`）
