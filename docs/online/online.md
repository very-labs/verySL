# 在线复制、局部驻留和恢复

[P8 统一正文视图、流式持久化与验证](blob.md) 汇总 [分段存储](blob-store.md)、[文本快照](blob-live.md)、[窗口传输](blob-window.md)、[缓存](blob-cache.md)、[持久恢复](blob-persistence.md) 和 [C 接口](blob-c.md)。

## P0 工作树审查与分层

```mermaid
flowchart TD
  M[Model / verified VSLB / FrozenModel / MappedModel] --> V[ModelView]
  V --> S[SharedSchema]
  S --> E[EditLayer / ComposedView]
  H[宿主事实日志与权限] --> P[按订阅投影]
  P --> C[ChangeSet]
  C --> E
  E --> A[Publisher / 有界共享历史]
  A --> F[增量帧和分段检查点]
  F --> R[Replica / Applied Ack]
  A --> J[可选持久日志和检查点]
  J --> A
  R --> D[可选副本存储 / Durable Ack]
  R --> X[可选预测与请求回执]
  P --> T[Timeline / 有序索引]
  T --> W[版本化页面与实时后缀]
  W --> L[Window / 局部水位]
  L --> K[可丢弃页缓存]
  F -.-> N[宿主传输适配 / 可选]
  W -.-> N
  A --> B[Live C ABI]
  R --> B
  D --> BC[Storage C ABI]
  J --> BC
  X --> BX[Prediction C ABI]
  T --> BW[Window C ABI]
  L --> BW
  K --> BW
```

箭头表示数据流或接口暴露。verySL 不调用传输层。读模型、同步、窗口、持久化和预测可按链接目标分别选择。没有全局时钟或后台线程。对同一可变对象串行调用，跨线程传递不可变编码包。宿主对认证、密钥、操作授权和流调度负责。

|现有实现|复用决策与限制|
|---|---|
|[内存布局](../memory-layout.md) 与 Schema|可变模型的视图是借用，调用者须冻结写入。映射走 runtime 的只读 HAL。冻结快照用已验证的字节持有别名共享指针。字段 ID 按名字稳定，须结合原型检查。字典下标仅对同布局有效。默认值参与 base hash。|
|[稀疏层与 Live](layer-sync.md)|事务在写时复制的页上计算，发布前验证预算和目标摘要。Splice/Move 支持可变顺序，Move 定位源 ID 需要扫描。AppendText 按字节末尾校验，SetField 可最终修订，ResetField 恢复原型。|
|编码与历史|按名帧保留兼容。适用且更小时选用绑定 Schema 的自适应帧。按完整 Ack 和双预算补发，共享包可跨淘汰。完整帧上限 16 MiB 和 262144 项。大状态用显式检查点预算及分段 writer。reader 在 finish 前只改暂存层。|
|旧 C ABI 与预测|原 LivePatchSession 处理文档差分与回滚。新增 C 接口封装既有在线对象。Predictions 是临时展示层，reconcile 检查世代及字段可用性。|
|LocalVersionStore、Bake 和映射|版本库分别替换 blob、修订及分支引用。Bake 用锁、临时目录和旧目录恢复制品。它们没有逐流连续性及持久屏障语义。映射适合不可变基础，不能把仍在轮转的文件当作稳定快照。|

### 三种保存策略

|模式|保存内容|重开时依据|
|---|---|---|
|内存|Publisher 历史和 Replica、临时预测|丢失后向权威端重取，纯内存 Ack 只能供进程内恢复|
|可丢弃缓存|限定作用域的窗口页与文本片段|离线显示上次验证内容，联网核对权限、epoch、基线及缺口。缓存失效可整页丢弃，不据此删除权威历史|
|长期持久化|有校验的日志、检查点、投影处理位置和持久 Ack|只使用完整提交并经过后端屏障的状态。恢复后核对身份、顺序、目标摘要，损坏时停止并报告|

存储选择限定在扩展。自建分段文件还需实现跨平台文件锁、截尾判别、目录同步、双写恢复和索引。SQLite 为移动端提供事务与索引，能将数据和位置放在同一提交中。付出的成本包括库体积、页写放大和单写者争用。逻辑复制日志和 SQLite 自己的 WAL 有独立生命周期，不能用数据库 WAL 偏移作来源游标。应用需要自行配置可靠文件系统并管理密钥、备份和权限回收。

### 位置与生命周期

事实历史由宿主保留。投影可以合并多个事件，也可以为一个事件生成多个操作。每个投影独立记录已处理的来源水位。没有状态变化时只推进处理水位，保留最近一次实际发布的 Ack。重建时以投影版本、schema、base 和权限为边界切换 epoch，回放授权事实，重新建立检查点。可合并的当前状态和临时展示不能替代不可丢失的事实。外部操作另用 request ID 关联结果，执行幂等和重试策略归宿主。

完整 Ack 的 stream、epoch、revision、cursor、hash 必须一起比较。页游标是排序边界，订阅游标表示已消费的变更，窗口只验证局部覆盖及页面摘要。首屏取得的截面是订阅起点，之后按连续后缀接入。超出保留期时重取目标窗口。旧页和实时变更冲突时禁止回滚，允许显式失效后重读。不同客户端可共享同一授权投影的包，过滤范围或字段后必须独立维护水位和摘要。

### 阶段验证记录

- P0 在 macOS arm64 的 Release 构建启用预测，关闭新增模块。原常规测试 59/59 通过，排除 mutation。可用下列命令复测。

```sh
cmake -S . -B build/base -DCMAKE_BUILD_TYPE=Release -DVSL_BUILD_PREDICTION=ON -DVSL_BUILD_TESTS=ON
cmake --build build/base -j 6
ctest --test-dir build/base -E mutation --output-on-failure
```

## P1 从 C11 与 Swift 使用在线接口

从[最小 C11 程序](../../tests/online_sdk/minimal.c)开始。它建立共享 Schema、安装初始快照、提交一次 Splice 并检查副本的应用结果。完整流程见 [Live C 接口与生命周期](live-c.md)、[存储 C 接口](storage-c.md)和 [Swift 导入测试](../../tests/online_sdk/live.swift)。接口是静态库，C 调用方用 C++ 链接器完成最终链接。Swift 测试覆盖选项初始化、版本、句柄、UTF-8 参数和批次清理。完整同步往返由 C11 测试覆盖。

| 开关 | 新增目标 | 依赖与边界 |
|---|---|---|
| `VSL_BUILD_LIVE_C` | `vsl_live_c` | 使用已有 Live。传入旧模型句柄时同时链接同一构建的 `vsl_c` |
| `VSL_BUILD_WINDOW` | `vsl_window` | C++20 标准库，独立索引和窗口协议 |
| `VSL_BUILD_STORAGE` | `vsl_storage` | Live 和 SQLite3，另可接宿主事务接口 |
| Storage 加 Live C | `vsl_storage_c` | 共享 Schema、变化批次及数据包句柄 |
| Storage 加 Window | `vsl_window_cache` | 可丢弃的 SQLite 页与文本缓存 |
| Window 加 Live C | `vsl_window_c` | [窗口 C 接口](window-c.md)，加 Storage 时提供缓存接口 |
| `VSL_BUILD_PREDICTION` 加 Live C | `vsl_prediction_c` | 复用可选的 `vsl_prediction` |

安装目标使用 `verySL::` 前缀。新增开关默认关闭，`VSL_RUNTIME_ONLY` 跳过这些目标。启用存储的安装包会在 `find_package` 时查找 SQLite。要发布无 SQLite 的 SDK，构建时关闭存储。纯 C 或 Swift 可直接用有消息边界的传输发送 Live 包和窗口页。通用字节流适配器提供 C++ 接口。

## P2 选取窗口与更新正文

[完整窗口示例](window.md)演示 `latest(50)`、`before`、`follow_tail`、锚点和旧页刷新。[百万条测试](../../tests/cpp/test_window.cpp)用独立完整集合核对 100 次前翻，穿插追加和双客户端读取，另查稀疏键、重叠、撤回、跳转、过期和重复。`Timeline` 的权威索引在内存中，保留已删 ID 防止复用。数据量限制仍需在权威端评估。设备端按条数和计费字节控制驻留。单页上限 16 MiB，超大正文应分开读取。

持续生成的文本可先在宿主合并多个 token，再以当前字节长度为 offset 提交 `AppendText`。网络分片与 UTF-8 码点不对齐，显示端保留未完成的字节序列。完整纠正用 `SetField`，恢复默认值用 `ResetField`。临时预览可丢弃。只有已提交内容能用修订恢复，重连时根据已确认长度重放。不要把可见字符数当成字节位置。

## P3 持久恢复与来源投影

[持久化契约](persistence.md)给出发布、恢复、轮转和存储回调示例。[故障记录](journal-faults.md)覆盖 14 组子进程中断及数据库破坏测试。检查点分批写入备用槽，校验后原子切换。启动会校验保留历史，只应用检查点后的记录。操作回执跨压缩保留原包，宿主可在重试期结束后显式释放。没有可靠存储屏障时不能发出持久确认。

[投影示例](../../tests/online_sdk/projection.cpp)让两个订阅分别消费四条事实。受限订阅只生成两次发布，来源水位为 4，投影游标为 3，修订为 2。它从旧检查点重开，补一帧追平，并用新世代重建核对状态摘要。无权限事实只推进本地水位。授权应先于构造变化和选择原型，连默认值、附属正文与标识也需审查。来源游标若会暴露受限活动频率，宿主须另行映射成对外安全的位置。

直接调用 `Publisher::publish` 的提交回调时，先编码并为历史分配空间，回调抛错会撤销候选提交。禁止重入。`restore` 仅用于身份与预算一致的空发布者，恢复状态不重造历史。若使用借用的模型，恢复后继续保持该模型只读且存活。常规持久化建议使用 `PersistentPublisher`。

## P4 订阅、缓存与移动端

先核准宿主、账号、订阅和权限版本，再按集合、epoch、排序与基线选择[离线缓存](window-cache.md)。首屏取得订阅位置，前翻时保留可见锚点。页面过旧时刷新，超前时先补缺口，保留期已过则重取首屏或锚点附近的窗口。局部失效只重取有关范围。兴趣过滤不能用于授权。后台暂停预取，取消未完成的请求，收紧邻页和发送队列预算。回到前台重新核准身份再补发。退出账号时清理缓存并撤销密钥。SQLite 文件默认明文，应用负责加密、备份排除和权限隔离。

## P5 操作回执与宿主传输接入

[预测反馈](feedback.md)描述请求 ID、期望世代与修订、结果修订和游标。Accepted 只说明已受理，Applied 回执到达时仍需等权威状态推进到目标位置再清理预测。拒绝、冲突、过期、换代和对象消失均应撤销相应临时显示。执行端自行持久化请求去重和外部副作用结果，复制日志无法为外部操作提供恰好一次保证。

1. 宿主传输层负责认证、加密、拥塞控制、连接迁移与多流调度。应用先核对路由、授权、Schema 与基础摘要。使用消息边界时直接交付完整包。逻辑流 ID 跨连接稳定，可在同一连接上复用多个订阅。
2. 可靠有序字节流可用 [StreamDecoder](../../src/live/include/vsl/live/stream.hpp)。头为小端 u32 载荷长度、小端 u64 路由和一字节类型，1 为帧、2 为检查点块、3 为窗口。按 `push` 返回量推进输入，`ready` 后先 `take`，剩余输入继续处理。包长超过上限或头非法时丢弃该流并重建，路由仍需与内层身份比对。连接更换时 `reset` 丢弃半包。
3. `stream_header` 和共享载荷可分散发送，二者都要活到异步完成。对每个订阅限制字节与在途包数，队列满时停止拉取。检查点和实时包分队列调度，单一有序流只在完整消息之间切换。16 或 48 KiB 是测试载荷预算，若限制包含封装还需扣除头部。单帧过大时根据 `required_bytes` 调整，或使用分段快照。
4. 冻结检查点后暂存同流后缀，完成安装再逐帧应用。排队超预算可放弃暂存并从确认点重取。换连接后按最后有效 Ack 补发，持久副本使用 Durable Ack。[分段与重连测试](../../tests/cpp/test_online_stream.cpp)覆盖逐位置拆包、背压、双预算、快照与增量交错、断线和重发。未接入实际传输服务。

## P6 验证与复现

macOS arm64、AppleClang 21、SQLite 3.54.0 上，Release 与 ASan 加 UBSan 各通过 68/68，独立安装包通过 6/6，Swift 导入程序通过。最小运行时和无 SQLite 的 Live C 加窗口均独立构建成功。四个变异在隔离源码副本中分别触发 5、2、2、1 个失败检查，副本仅将脚本的 Git 恢复改成从原始文件恢复，关闭无关扩展。原脚本会还原源码，仅在干净副本运行。[手动 CI](../../.github/workflows/online.yml)提供 Linux、Windows 与 macOS 的验证入口。本次未运行远程 CI、移动真机、断电或真实网络测试。

[基准、内存和命令](online-bench.md)记录 10 万、100 万、200 万三档。百万条已建索引取最近 50 条 p50 为 0.958 µs，含编解码与新副本合并为 18.375 µs，首屏 4709 B，窗口净普通堆分配 10416 B。百万结构化行纯检查点恢复约 212 ms。两项负载不同，均未计网络往返。16 MiB 正文追加中位数 0.375 µs，扩容时单次可达约 1.4 ms。

```sh
opts='-DVSL_BUILD_TESTS=ON -DVSL_BUILD_PREDICTION=ON -DVSL_BUILD_LIVE_C=ON -DVSL_BUILD_WINDOW=ON -DVSL_BUILD_STORAGE=ON'
cmake -S . -B build/online-release -DCMAKE_BUILD_TYPE=Release $opts
cmake --build build/online-release -j 6
ctest --test-dir build/online-release -j 4 --output-on-failure
cmake --install build/online-release --prefix build/online-sdk
cmake -S tests/online_sdk -B build/online-consumer -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$PWD/build/online-sdk"
cmake --build build/online-consumer -j 4
ctest --test-dir build/online-consumer --output-on-failure

flags='-fsanitize=address,undefined -fno-omit-frame-pointer'
cmake -S . -B build/online-san -DCMAKE_BUILD_TYPE=RelWithDebInfo $opts \
  -DCMAKE_C_FLAGS="$flags" -DCMAKE_CXX_FLAGS="$flags" -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address,undefined
cmake --build build/online-san -j 6
ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ctest --test-dir build/online-san -j 4 --output-on-failure

# macOS
swiftc -import-objc-header build/online-sdk/include/vsl/vsl_live_c.h tests/online_sdk/live.swift \
  -Lbuild/online-sdk/lib -lvsl_live_c -lvsl_live -lvsl_compose -lvsl_text -lvsl_wire -lvsl_model -lvsl_runtime -lc++ -o build/swift-live
build/swift-live
```

## P7 验证与升级

1. [窗口](window.md)的普通 `reset` 检查同修订重叠内容。只有宿主验证权威来源并提供预期位置后，才应使用 `reset_authoritative` 覆盖分叉。
2. [持久补发](persistence.md)按可见修订查找。百万次空水位之间补一包，实测读取一条日志和两条索引，内存后端单次 3.583 µs。回归判断读取数，不对耗时设门限。
3. 内联页继续使用 VSW1，带正文引用的页使用 VSW2。升级前协商接收能力。实测 32 MiB 和 128 MiB 正文均可从 153 B 单行页取得引用，再分块还原。多行页仍有 16 MiB 总上限，宿主应控制行数和内联阈值。权威端保留当前正文，`TextReader` 也会累积完整内容。
4. 升级前备份旧库，迁移后的新头无法由旧版直接打开。自定义 C++ 存储后端需要重新编译，旧回执迁移需实现 `visit_keys`。[SQLite 只读快照](store-concurrency.md)可和写入并行。同一对象由宿主串行调度，分批检查点允许在批次间发布。磁盘预留两代空间，副本安装外部快照仍是单次替换事务。
5. [窗口 C ABI](window-c.md)可用独立目标消费。[预测](feedback.md)可借用 [持久副本](storage-c.md)的已应用视图。副本销毁前停止使用借用，重开后重新取得视图。
6. [联合压力测试](../../tests/cpp/test_online_soak.cpp)使用独立的发布端和副本 SQLite 文件。每四次来源推进发布一次约 8 KiB 正文，每 64 次冻结检查点并轮转，每 128 次重开，检查重复包、乱序、提交失败、过期补快照、请求重试及回执数量。短测默认 256 次，`VSL_LONG_TESTS` 增加 10,000 次用例。

按 P6 配置追加 `-DVSL_LONG_TESTS=ON`。macOS arm64 上 Release 与 ASan 加 UBSan 各通过 72/72，独立安装消费通过 7/7，Live 和窗口 Swift 示例通过。另验无存储的 C 接口、独立运行时及 iOS arm64 静态库交叉编译。[手动 CI](../../.github/workflows/online.yml)覆盖 Linux、macOS、Windows，本次未执行远程矩阵或移动真机测试。

```sh
VSL_TEST_MILLION=1 ctest --test-dir build/online-release -R '^vsl_persistent$' -V
ctest --test-dir build/online-release -R '^vsl_online_soak' -V
build/online-release/test_online_soak 100000
```

额外 100,000 次实测重开 781 次。表中仅计 `publish` 或 `advance`，不含 `step_checkpoint`、压缩和重开时间。同期还有其他测试运行，单次结果不能用作延迟保证。

| 调用时机 | 次数 | p50 ms | p95 ms | p99 ms | 最大 ms |
|---|---:|---:|---:|---:|---:|
| 无待写检查点 | 67,195 | 0.431 | 1.637 | 2.319 | 62.953 |
| 冻结后至切换前 | 32,805 | 0.419 | 1.614 | 2.284 | 60.151 |
