# 持久发布与副本恢复

启用 `VSL_BUILD_STORAGE=ON` 后链接 `verySL::vsl_storage`，包含 `<vsl/storage/persistent.hpp>`。该可选目标依赖 SQLite3 和 Live。关闭开关时，核心库与 Live 可以单独使用。

## 首次启动与重启

每个存储空间对应一个发布端或一个副本。使用 UTF-8 文件路径。以下示例中的 `schema` 是调用方创建的 `compose::SharedSchema`，`changes` 是一次有效的 `compose::ChangeSet`。

```cpp
using namespace vsl::storage;
Options opts;
opts.scope = {"example-host", "example-user", "tasks", 1};
PersistentPublisher source(open_sqlite("publisher.db"), schema, 10, 1, opts);
PersistentReplica sink(open_sqlite("replica.db"), schema, 10, opts);
if (!sink.ack().epoch) {
    auto writer = source.begin_checkpoint();
    auto reader = sink.reader();
    while (!writer.done()) {
        if (reader.append(writer.next(65536)).delivery != vsl::live::Delivery::Applied)
            throw Error("checkpoint rejected");
    }
    if (sink.install(reader).delivery != vsl::live::Delivery::Applied)
        throw Error("checkpoint installation failed");
}
auto packet = source.publish(changes, 100, "operation-100");
if (!packet.empty()) sink.receive(packet);
auto confirmed = sink.durable_ack();
```

重建对象会从存储恢复。命名空间绑定宿主、用户、订阅、权限版本、模式摘要、基础模型摘要、流、发布端世代和分段宽度。空 `Scope` 适用于独占且无需用户隔离的库。多用户应用应填写所有授权字段，并由宿主在打开前重新校验权限。权限变化或发布端换代时改用独立存储空间。副本通过新世代的完整快照切换，拒绝过期世代和同版不同摘要。每个对象由宿主串行访问。另一个实例修改存储后，旧实例的下次写入会被拒绝，需重建对象再继续。

## 事务和确认

`publish` 按递增来源游标提交一次变化，成功后返回 Live 数据包。`publish_batch` 将一组变化放入同一后端事务，每个元素都有独立游标和可选操作 ID。任一元素失败时整批回滚。空变化或 `advance` 只推进 `watermark()`，没有网络包，`head()` 的修订和游标保持原值。宿主在 SQLite 提交返回后可以使用水位恢复上游消费位置。

操作 ID 最长 4096 字节。相同 ID 和相同原始请求及游标返回首次提交的数据包，冲突会抛出异常。重试时应保持原始变化顺序。回执跨日志轮转保留，每个 ID 额外存一份原包。长期高流量场景应为回执预留空间。请求摘要和记录校验使用 64 位非加密哈希，用于检测意外损坏。需要防篡改或防止整个数据库回滚时，宿主还需提供可信签名或外部单调计数。

默认永久保留回执。宿主确认不再需要重试某个来源游标及更早的请求后，可调用 `release_receipts_through(cursor)` 原子删除这段回执和顺序索引。返回删除数量。边界只能前进到 `watermark()`，重复释放同一边界返回零。释放后重试原游标会失败，批量提交也会整体回滚。原 ID 可用于更大游标的新事务，因此宿主不能给重试分配新游标。释放不删除日志内的操作 ID，也不推进投影确认点。大批量回收可按多个递增的游标分段执行。

`stats()` 的 `receipt_count` 和 `receipt_bytes` 分别表示未释放回执个数和编码值总字节数，包含 ID、摘要和原包，不含键、顺序索引与数据库页。`oldest_receipt_cursor` 是最早未释放回执的来源游标，没有回执时为零。`released_through` 是最近一次已提交的释放边界。

| 后端或能力 | 提交成功时 | `flush()` 成功时 |
| --- | --- | --- |
| `open_memory()` | 同一存储对象内可重开 | `durable_ack()` 始终为空 |
| 宿主 `FileCache` | 文件缓存可见，持久点不变 | 屏障成功后才推进持久点，重开后先重新执行屏障 |
| `open_sqlite()` | WAL、`synchronous=FULL` 和 `fullfsync=ON`，事务提交即推进持久点 | 额外请求完整 WAL 检查点，遇到繁忙或 I/O 错误会抛异常 |

SQLite 的持久性依赖文件系统与设备正确执行同步操作。运行中备份使用 SQLite 备份接口，避免只复制主文件而遗漏 WAL。独立追加文件还需实现断写恢复、同步和原子替换，因此内置磁盘后端选择 SQLite。宿主可实现 `Store` 和 `Transaction` 对接现有数据库。事务回调必须同步执行一次、读到本次写入、隔离并发写入，异常时撤销全部修改，成功返回后才允许暴露新状态。`count` 统计以 `/` 结尾的键前缀。`FileCache` 实现必须确保屏障前的状态可原子恢复，并保证 `flush` 覆盖此前提交。无可靠屏障的后端应声明 `Memory`。故障回调仅供测试，不得重入存储对象。

副本 `received_ack()` 表示通过 Live 校验的候选确认点，可领先于本地提交。`applied_ack()` 与 `ack()` 表示当前可见视图。`durable_ack()` 是可向对端确认的持久点。只向对端报告持久点。写入失败时副本保留旧视图，重启仅使用存储中已提交的状态。分块接收时，`reader()` 隔离暂存状态，`install()` 验证预期确认点和同一份共享模式后原子替换旧检查点与日志。安装失败后应重新构建接收器并重传。小型状态也可用 `checkpoint_packet()` 和 `receive()` 初始化。

## 保留、检查点与按预算读取

日志按递增序号追加。每条记录含来源游标、模式与基础摘要、前后确认点、事务 ID、载荷、前一记录摘要和本条校验值。确认点包含流、世代、修订、投影游标与状态摘要。`read(after_sequence, budget)` 和发布端 `read_after_cursor(cursor, budget)` 分别按序号或来源游标排他读取，`next` 沿用输入单位。预算限制返回的编码记录总字节及条数。`required_bytes` 指向第一条尚未返回的记录大小。若 `expired` 为真，当前位置已被压缩，需要获取检查点。`resume(peer, budget)` 仅返回 Live 数据包，忽略纯水位记录，历史过期时走分块检查点。

发布端在写日志时为每个可见修订同步保存一个 80 字节的索引值，包含前置确认点、日志序号、包长度和校验值。`resume()` 按修订直接定位，无需逐条扫描纯水位记录。每次最多读取 `min(Options::max_resume_records, budget.max_packets)` 条日志，索引读取次数至多为返回包数加一，额外一次用于给出 `required_bytes`。默认 `max_resume_records` 为 `SIZE_MAX`。限制为零时，有待补发数据的有效请求返回 `BudgetExceeded`。这个限制只针对可见包补发，按来源游标读取仍需二分定位日志。

内置 SQLite 后端通过独立的只读连接执行 `read_transaction`，用于已升级库的重开校验、日志查询、补发、单次旧游标重试和暂存分块校验。读回调在一致快照中执行并拒绝写入。自定义 `Store` 默认通过普通事务加只读包装实现。新库初始化和旧库升级会在写事务内重新读取头记录。旧库首次升级会从保留日志重建可见索引，从全部未释放回执按游标排序重建顺序索引，包含已压缩的事务。迁移期间需要额外内存保存这些 ID 和游标。自定义后端有旧回执时需支持 `Transaction::visit_keys("op/", visitor)`，回调中只读取数据。升级失败时整个事务撤销，成功后旧版程序无法打开扩展头。升级前建议备份。

`checkpoint(chunk_bytes)` 从固定视图构建下一代检查点，默认每批最多处理 8 块，同步运行至切换完成。单块预算须大于 `CheckpointWriter::overhead`。默认块大小为 64 KiB，`Options::limits` 默认允许 1 GiB 逻辑状态及 33554432 项。它限制可恢复的投影状态，物理磁盘配额由宿主管理。

需要与发布交错时调用 `start_checkpoint(chunk_bytes)` 冻结当前视图，分次调用 `step_checkpoint(max_chunks)`，返回 `true` 时新一代已生效。写入非活动槽、清理旧块和读回校验分批进行，最后在短事务内切换清单和活动槽，保留冻结后的发布、释放及压缩结果。`checkpoint_pending()` 查询进度，`cancel_checkpoint()` 放弃当前构建。取消或崩溃时恢复只读取已提交的活动槽，非活动槽由后续构建复用。磁盘应为两代检查点预留空间。接收端 `install()` 仍以单个事务完成权威替换，并取消进行中的本地构建。

`compact(keep)` 校验检查点后删除其覆盖的历史，至少保留尾部 `keep` 条记录。`rotate(n)` 先生成检查点，再只删除旧的完整逻辑段，保留最近 `n` 个完整段与未满的一段。默认每 256 条封段，段边界记录链摘要。轮转两阶段之间崩溃只会多保留历史。SQLite 可复用空闲页，文件尺寸可能保持不变。

恢复先核对头记录、行数、清单和分块，再检查保留日志中的序号、链摘要、回执、段边界及确认点，只把检查点之后的后缀应用到状态。缺失、损坏或不连续都会拒绝打开。完整校验成本与保留记录量有关。`stats()` 中 `log_bytes` 与 `checkpoint_bytes` 统计编码数据，排除数据库页、索引、回执和 WAL。`replayed_records` 统计启动时处理的后缀记录，包含只推进水位的记录。

## 验证

```sh
cmake -S . -B build/storage -DVSL_BUILD_STORAGE=ON -DVSL_BUILD_TESTS=ON
cmake --build build/storage --target test_persistent test_journal_faults
ctest --test-dir build/storage -R 'vsl_(persistent|journal_faults)' --output-on-failure
cmake -E env VSL_TEST_MILLION=1 ctest --test-dir build/storage -R '^vsl_persistent$' -V
```
