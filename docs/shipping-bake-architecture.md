# Shipping Bake 架构设计（封闭世界特化与极简运行时）

`vsl bake` 负责项目全量和增量发布，`vsl bake-aot` 保留单文档入口。宿主只需要链接 `verySL::runtime`。

---

## 1. 设计动机：开发态开放增量 × 发布态封闭特化

`verySL` 的核心定位是**“结构是语言，语义是载荷”**，因此核心层（L0–L5）**绝不**放弃开放多态与增量编译：
- **开发态（Editor / LSP / Hotfix）**：必须支持外部 Profile / `IRulePass` / `ICompileOp` / `IExtension` 动态注册与热卸载、毫秒级增量解析与 Sema、可变 `Model`、`vsl_compose` 多层覆盖与 `vsl_live` 差分热更。
- **发布态（Shipping / Offline Bake）**：在打包构建边界，参与发布的 Profile 集、文档集、目标平台与 `#[Variant]` 选择**在那一刻已经封闭**。利用这一封闭世界假设，可以在离线烘焙期完成所有高成本推导与特化，使 Shipping 运行期达到：
  - **0 规则求值**（无需链接/运行 R1–R4 展开引擎）；
  - **0 文本解析与动态多态分发**；
  - **映射后零拷贝访问**。句柄和校验临时结构仍可能分配内存。

---

## 2. 六阶段封闭世界烘焙流水线

```text
[Workspace .vsl/.vslb + Profiles + Variant Matrix + Target]
                          │
        ┌─────────────────▼─────────────────┐
        │ Stage 0: 闭包收集与版本指纹锁定    │  流水线版本 + 内容哈希
        └─────────────────┬─────────────────┘
                          │
        ┌─────────────────▼─────────────────┐
        │ Stage 1: 静态层展平与 Variant 剪枝 │  vsl_compose (sublayers / #[Variant] / #[Inactive])
        └─────────────────┬─────────────────┘
                          │
        ┌─────────────────▼─────────────────┐
        │ Stage 2: 全程序 R1–R4 特化展开     │  CompiledRuleSet + ExpandBumpArena + ExpandGraphPool
        └─────────────────┬─────────────────┘
                          │
        ┌─────────────────▼─────────────────┐
        │ Stage 3: 冷数据与编辑器元数据剥离  │  StripPolicy (SPAN/SRCE/Provenance/Bookkeeping/Replaced)
        └─────────────────┬─────────────────┘
                          │
        ┌─────────────────▼─────────────────┐
        │ Stage 4: 按访问形态分流冻结产物    │
        │  ├─ 随机图/树  -> 16B 对齐 .vslb   │  VslbView::open_verified()
        │  ├─ 批量数值表 -> 64B+4K 错位 SoA  │  PackedSoaTable / PackedAoSoaTable
        │  └─ 顺序指令流 -> 变长内联 .vslc   │  CommandStreamView::open_verified()
        └─────────────────┬─────────────────┘
                          │
        ┌─────────────────▼─────────────────┐
        │ Stage 5: 确定性打包与烘焙清单      │  VSPK Pack (build_pack / PackStore) + ShippingBakeManifest
        └───────────────────────────────────┘
```

### 各阶段职责与不变量

| 阶段 | 输入 | 输出 | 关键不变量 |
|---|---|---|---|
| **Stage 0 闭包锁定** | Workspace 根目录、Profile 列表、目标 `variants` 映射 | 确定性排序的输入清单 + 全局指纹 | 同输入必然产出同字节（位级确定性）；缺失依赖或循环引用在此阶段报错中止 |
| **Stage 1 静态展平** | 多层文档 + `ComposeOptions::sublayers` / `variants` | 单层规范 `Model` 集合 | 所有子层递归展平、非匹配 `#[Variant]` 分支与 `#[Inactive]` 子树彻底移除、直接求值的静态标量 `${ref}` 折叠 |
| **Stage 2 特化展开** | 展平 `Model` + `CompiledRuleSet` + `CompileOpRegistry` | 降级后 `RuleContext`（或 `ExpandGraphPool`） | R3 展开达到不动点（环检测 `E0402`）；所有高阶宏节点标记 `replaced` 并完成入/出边重连 |
| **Stage 3 剥离** | 降级结果 + `StripPolicy` | 精简后的发布态 IR | 强制移除 `SPAN` / `SRCE` / 已替换高阶节点；按策略剥离 `#[Provenance]` 与编辑器专用 bookkeeping 键 |
| **Stage 4 分流冻结** | 精简 IR | `.vslb` / `.vslc` | 项目烘焙在发布前对两种文件执行 `open_verified()` 自检 |
| **Stage 5 打包清单** | 冻结产物集合 | `VSPK` 包（`build_pack` / `PackStore`）+ `ShippingBakeManifest` | 记录每个产物的逻辑路径、格式版本、内容哈希、字节偏移与依赖指纹，支撑增量重烘与热更基线比对 |

---

## 3. 项目发布

```sh
mkdir -p build/demo/src
printf 'package /demo\nA : int32 = 7\n' > build/demo/src/demo.vsl
build/vsl bake --workspace build/demo/src --out build/demo/dist --jobs 4
build/vsl bake --workspace build/demo/src --out build/demo/dist --jobs 4
```

C++ 入口为 `vsl::bake::bake_project(const ShippingBakePlan&)`。递归扫描 `.vsl` 与 `.vslb`，跳过符号链接、指定的 Profile 和本次输出。每个基础文档保留相对目录，生成 `.vslb` 和 `.vslc`。项目输出应使用专属目录。未知文件、无法辨认的清单或路径冲突会中止发布。

| 参数 | 用途 |
|---|---|
| `--profile P` | 按提供顺序加载，编译一次供所有文档复用 |
| `--layer base.vsl=overlay.vsl` | 工作区相对路径，可重复，按从弱到强的顺序叠加 |
| `--variant K=V`、`--target NAME` | 选择变体和编译目标，目标默认为 `shipping` |
| `--keep-provenance`、`--strip-mount NAME` | 默认剥离来源、EditorOnly、Bookkeeping 与 Variant。可保留来源或追加要剥离的挂载名 |
| `--no-pack` | 只写散文件及清单 |
| `--full` | 忽略缓存，重新计算所有文档 |

只折叠直接引用可解析静态标量的求值表达式。字符串内插、动态表达式和自定义运行时逻辑不在该折叠范围。项目图使用 IDX2 索引，按 `/demo/A` 查询。命令流按顺序消费。

清单记录目标、Profile 指纹、项目快照和每个产物的格式版本、路径、字节数、XXH3、传递输入指纹及包内偏移。未变化时仍读取输入并校验散文件和包，跳过文档解析、规则计算和发布。局部变化时重新解析、组合、解析依赖和打包，只为未命中的文档运行烘焙。流水线改变输出语义时应递增 `project.cpp` 中的 `bake-vN`。XXH3 用于发现意外损坏，无法提供来源认证。

同一输出使用常驻的同级 `.lock` 文件协调写入。新目录 `.baking` 的产物校验完成后才替换输出。进程在两次改名之间退出时，下次烘焙依据 `.journal` 恢复 `.previous`。读者可能短暂看到路径缺失，需在更新窗口重试。无法确认归属的数据会阻止自动清理。这里保证进程退出后的可恢复性，未提供断电持久化保证。

## 4. 独立只读 SDK

```sh
cmake -S . -B build/rt -DVSL_RUNTIME_ONLY=ON -DCMAKE_BUILD_TYPE=MinSizeRel
cmake --build build/rt --config MinSizeRel
cmake --install build/rt --config MinSizeRel --prefix "$PWD/build/sdk"
cmake -S tests/runtime_sdk -B build/sdk-smoke -DCMAKE_PREFIX_PATH="$PWD/build/sdk" -DCMAKE_BUILD_TYPE=MinSizeRel
cmake --build build/sdk-smoke --config MinSizeRel
build/sdk-smoke/runtime_probe build/demo/dist/shipping.vspk measure demo.vslb
```

宿主使用 `find_package(verySL CONFIG REQUIRED)` 和 `target_link_libraries(app PRIVATE verySL::runtime)`。C11 可包含 `<vsl/runtime/runtime.h>`，使用 C++ 链接器。打开失败返回空指针，地址未命中返回 0。所有借用字节只在句柄存活且映射文件内容稳定时有效。

```c
VslRuntime* graph = vsl_runtime_open("build/demo/dist/shipping.vspk", "demo.vslb");
if (graph) {
    uint32_t entry = vsl_runtime_find(graph, "/demo/A", 7);
    (void)entry;
    vsl_runtime_close(graph);
}
```

散文件的第二个参数传 `NULL`。C++ 批量读取推荐持有 `vsl::runtime::Mapping`，用 `vsl::wire::PackView::open_verified(mapping.bytes())` 一次验证整个包，再用 `get()` 获取子视图并交给 `VslbView::open_verified` 或 `vsl::rules::CommandStreamView::open_verified`。旧的未对齐 VSPK 需要重新烘焙。独立 SDK 未链接模型构造、规则执行、文本解析及版本库实现。开发用 SoA 转换仍需完整模型库。

## 5. 性能与一致性复测

```sh
python3 scripts/bench-shipping.py --cli build/vsl --probe build/sdk-smoke/runtime_probe --output build/shipping.json
```

默认运行 6 份仓库示例和 512 份生成文档，每份含 64 个附加字段。可用 `--workspace DIR --profile FILE` 在临时副本上测量实际项目。脚本比较串并行、无修改、局部修改与独立全量输出，逐字节检查清单、散文件和包。烘焙记录单次进程墙钟时间，探针记录打开和校验耗时及可用平台上的进程峰值 RSS，不清页缓存。手动触发 CI 时，三个平台分别保存 JSON 报告。
