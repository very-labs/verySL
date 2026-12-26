# verySL

[English](README.md) · [简体中文](README.zh-CN.md)

**verySL**（*very Structured Language*）是一门极简、自描述、强类型的通用结构描述语言，以及配套的 C11 / C++20 库。它想解决的不是“再做一个配置文件格式”，而是用同一套稳定结构表达配置、节点图、工作流、资产关系和运行时状态，让类型、引用、连线、约束和展开关系尽量在构建阶段完成检查、索引、比较和交付。

[核心理念](#核心理念) · [典型场景](#典型场景) · [语法速览](#语法速览) · [快速开始](#快速开始) · [选择接口](#选择接口) · [全部文档](docs/README.zh-CN.md)

## 核心理念

- **静态化与强类型**：能够在构建阶段确定的类型、引用、连接、约束和展开关系尽量静态化，让错误在构建期暴露，运行时拿到的是已验证、可直接索引和比较的结果。
- **零领域关键字**：核心 Parser 只处理结构、地址、值和关系；领域语义通过 **Schema**（字段、类型、默认值、约束）、**Profile**（领域约定、元信息、节点/Pin 解释）和 **规则**（检查、展开、转换）以数据方式扩展。
- **Package 与 VFS 抽象**：`package /project/config` 定义逻辑命名空间，与物理目录解耦；宿主可通过 VFS 统一提供磁盘文件、编辑器缓冲区、版本库对象或只读包，`using /project/shared` 用于导入其他包的可见声明。
- **引擎无关、按需链接**：从极小的只读 `verySL::runtime` 到完整的编辑、校验、LSP、在线复制与内存同步 SDK，均可按 CMake 目标自由组合。

## 典型场景

- **分层配置与校验**：基础层、平台层、环境层与临时覆盖层逐层合并（`compose` / `sparse-over`），发布前用 Schema 严格校验并精确定位错误路径（如拒绝 `/Queues/1/Size` 处的 `2.5`）。
- **节点图与工作流**：由节点图 Profile 把结构与关系解释为 Node、Pin 和有序执行体（材质图、行为树、AI 工作流、低代码流程），不把领域关键字写死在 Parser 里。
- **游戏资产与蓝图离线分析**：在 `ue/VerySL` 扩展中将资产与蓝图（如 `EventGraph`）映射为标准结构，无需启动编辑器即可做引用追踪、依赖查询和数据流分析；UE 只是应用领域之一，核心库零引擎依赖。
- **热更新与增量同步**：新帧先完整校验再按 generation 原子切换，读线程持有的旧帧始终有效；两端共享 Schema 时只传输变化字段（`ChangeMask` / 自适应精简帧），配合 `XXH3-64` 与 `Ack` 确认状态。
- **远程 Harness 与低带宽控制**：用 `.vslb` 与基于共享 Schema 的位图增量帧承载远程调试、参数调优与自动化控制，支持双向回执、断线补发与临时预测回滚。

## 语法速览

```vsl
package /project/config

Queue {
    Size : Int
}

BaseService {
    RetryCount : Int = 3
    TimeoutMs  : Int = 1000
}

HttpService : BaseService {
    Port : Int = 8080
    Queues : [Queue] = [{ Size = 4 }, { Size = 8 }]
}

ApiService : HttpService {
    Port = 9090
}

FirstSize  = ApiService.Queues.#0.Size
SecondSize = /project/config.ApiService.Queues.#1.Size
```

- **声明与继承**：支持 `Name : Type = Value`、`Name : Type { ... }`、`Name = Value`；`{}` 保序且成员唯一，`[]` 使用独立的 `.#N` 从零索引。
- **寻址与作用域**：`/` 定位命名空间，`.` 逐层访问成员，`.#N` 访问列表位置；嵌套对象内 `.Member` 锚定当前层，`..Member` 智能向上越过当前层，`../../Member` 精确回退指定层级。
- **关系与有序体**：
  - `=` 绑定值；
  - `<-` 建立输入关系（如 `Text <- "Hi"`）；
  - `->` 建立前向目标或回调块（如 `Then -> Print`、`OnLoaded -> { ... }`）；
  - `<->` 建立双向关系；
  - `=> { ... }` / `=> [ ... ]` 声明有序体，可由工作流或节点图 Profile 解释为执行流。
- **元信息**：`#[...]` 是挂载元信息的唯一入口（如 `#[ReadOnly, Unique]`、`#[Align(16)]`、`#[Range{ min = 1, max = 64 }, Default]`）；分类/内联元信息必须前置，后置位置仅允许纯引用形态 `#[!ref]`（如 `X = 1 #[!Common]`）。顶层 `!Name = [...]` 声明独立于对象树，保留共享引用且载荷内禁止嵌套挂载。

## 快速开始

需要 CMake 3.21+、C11 和 C++20 编译器。三个示例均纯内存运行，不访问网络也不改写工作文件：

```sh
cmake -S . -B build/start -DCMAKE_BUILD_TYPE=Release -DVSL_BUILD_TESTS=ON -DVSL_BUILD_EXTENSIONS=OFF
cmake --build build/start --config Release --target sdk_deliver sdk_validate sdk_reload
ctest --test-dir build/start -C Release -R "^sdk_(deliver|validate|reload)$" -V
```

| 要解决的问题 | 可运行源码 | 预期输出 |
|---|---|---|
| 把两份配置冻结成一个产物，重开后读取刷新间隔 | [C11 · 交付与读取](examples/sdk/deliver.c) | `documents=2 RefreshMs=250` |
| 覆盖配置中有一项类型错误，如何在发布前定位？ | [C++ · 合成与校验](examples/sdk/validate.cpp) | `rejected: /Queues/1/Size` |
| 拒绝错误更新后，如何安全切到新版并继续读取旧帧？ | [C++ · 本地热更新](examples/sdk/reload.cpp) | `generation 2: 16 -> 32` |

更多场景（撤销、增量检查、带类型的离线交付 [pack_types.c](examples/sdk/pack_types.c) / [read_types.cpp](examples/sdk/read_types.cpp)）见 [docs/use-cases.md](docs/use-cases.md)。

## 选择接口

| 需求 | CMake 目标 | 说明 |
|---|---|---|
| C11、跨语言或动态加载 | `verySL::vsl_c_shared` | 通过 [vsl_base.h](src/c_api/include/vsl/vsl_base.h) 的 `vsl_get_api` 按模块取表；保留 v1 接口 |
| 静态集成完整 C 接口 | `verySL::vsl_c` | 与动态库表一致；静态消费项目需启用 CXX |
| C++20 薄封装 | 上述两目标任选其一 | [vsl.hpp](src/c_api/include/vsl/vsl.hpp) 提供类型化取表与 RAII 句柄 |
| 直接操作模型、AST、规则或工具 | `verySL::core` | 原生 C++ 接口（[api-guide.md](docs/api-guide.md)），不作为跨编译器 ABI |
| 运行时内存绑定与同步（AoS / SoA / ECS） | `verySL::vsl_bind` | 细粒度单向 `MemorySource` / `MemorySink` 原语 + 可组合 `SyncBridge`、SIMD 列比对与批处理扩展（[说明](docs/runtime-bind.md)） |
| 离线产物校验、默认值补齐与本地热更新 | `verySL::vsl_offline` | `Offline` 组件；无需仓库或类型源文件 |
| 读取 `bake` 生成的只读发布包 | `verySL::runtime` | 独立只读 SDK（`VSL_RUNTIME_ONLY=ON`） |

`vsl_bind` 在 macOS arm64、Release `-O3` 下的基准（`test_bind --bench`）：
- AoS Shadow Watch（1,000 对象 × 11 字段）：`0.135 ms/tick`
- AoS Push Dirty（1,000 对象池中 1 脏对象）：`0.0001 ms/tick`
- SoA SIMD Chunk（10,000 实体 × 4 列）：`0.007 ms/tick`（约 `0.7 ns/实体`）

## 安装到自己的工程

```sh
cmake --build build/start --config Release
ctest --test-dir build/start -C Release --output-on-failure
cmake --install build/start --config Release --prefix build/sdk
cmake -S examples/sdk -B build/consumer -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$PWD/build/sdk"
cmake --build build/consumer --config Release
ctest --test-dir build/consumer -C Release -V
```

```cmake
find_package(verySL CONFIG REQUIRED)
target_link_libraries(app PRIVATE verySL::vsl_c)
target_compile_features(app PRIVATE cxx_std_20)
```

纯 C11 消费方省略最后一行。仅消费离线组件时使用 `find_package(verySL CONFIG REQUIRED COMPONENTS Offline)` 并链接 `verySL::vsl_offline`。

## 命令行与工作区

```sh
vsl codemod --workspace ./assets --rename-field Config:hp=health --dry-run
vsl codemod --workspace ./assets --rename-field Config:hp=health --backup ./backup --journal ./change.vsuj
vsl undo --workspace ./assets --journal ./change.vsuj
vsl bake --workspace ./assets --out ./dist/assets --jobs 8
```

- `undo` 校验写入后的文件哈希，拒绝覆盖后续修改。
- `compose` 按从弱到强顺序合并对象；`sparse-over` 生成可重放的覆盖层。
- `bake` 默认按内容摘要增量构建到专用输出目录（`--full` 强制重建）。

参考原型可用 `python3 -m unittest discover -s prototype/tests` 验证。

## 文档地图

| 主题 | 阅读顺序 |
|---|---|
| 语言与语义 | [定位](docs/positioning.md) → [文法](grammar/verysl.ebnf) → [当前结构规范](docs/spec.md) → [元信息](docs/metadata.md) |
| 文件与格式 | [二进制格式](docs/wire-format.md) · [地址和包](docs/language-package-vfs.md) |
| 接入与兼容 | [模块地图](docs/api-guide.md) · [集成示例](docs/use-cases.md) · [ABI 设计](docs/c-abi.md) |
| 同步与运行 | [在线复制与恢复](docs/online/online.md) · [分层同步](docs/online/layer-sync.md) · [运行时内存绑定](docs/runtime-bind.md) · [独立只读 SDK](docs/shipping-bake-architecture.md) |
| 架构与索引 | [分层架构](docs/architecture.md) · [决策](docs/decisions.md) · [项目缓存](docs/project-cache.md) · [全部文档](docs/README.zh-CN.md) |

## 与 JSON、YAML、Protocol Buffers 的关系

JSON 和 YAML 适合交换数据、写配置；Protocol Buffers 适合固定消息结构和高效序列化。verySL 关注的是结构从声明到运行时的整个过程：节点和关系、类型检查、分层覆盖、编辑、Diff、交付和版本切换。它不是要替代这些格式，而是在系统内部保存结构、类型和连接，在边界处转换成已有交换格式。

## 参考与致敬

verySL 在具体语法表达与工程实现上参考了以下项目：

- **[CUE](https://github.com/cue-lang/cue)** — Schema 与数据同构，类型、默认值和范围约束（如 `#[Range{ ... }, Default]`）与实例共用同一套声明语法。
- **[Nickel](https://github.com/tweag/nickel)** — 类型声明（`Port : Int = 8080`）与覆盖取值（`Port = 9090`）分离。
- **[HOCON](https://github.com/lightbend/config)** — 极简声明风格与直接路径引用（`ApiService.Queues.#0.Size`）。
- **[OpenUSD](https://github.com/PixarAnimationStudios/OpenUSD)** — 弱到强的分层组合（`compose`）与可回放稀疏覆盖（`sparse-over`）。
- **[Rust](https://github.com/rust-lang/rust)** — `#[...]` 属性挂载语法与明确诊断码（`E0133`、`E0135`）。
- **[TypeScript](https://github.com/microsoft/TypeScript)** — 结构化类型约束、精确错误路径与内置 LSP 体验。
- **[LLVM](https://github.com/llvm/llvm-project)** — 分层 IR 降维（R1–R4 规则管线）与来源追踪（Provenance）。
- **[Unreal Engine Iris / `FRepLayout`](https://dev.epicgames.com/documentation/en-us/unreal-engine/iris-replication-system-in-unreal-engine)** — `vsl_bind` 中借鉴的位图 `ChangeMask`、密集槽位调度、`SubObjectSpan` 整块跳过、休眠/优先级调度与 `KeyedListTracker` 增量列表（仅参考公开文档思路，不含 UE 源码）。

## 许可

[Mozilla Public License Version 2.0 (MPL-2.0)](LICENSE)。
