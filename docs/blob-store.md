# 不可变正文分段

配置 `VSL_BUILD_BLOB_STORE=ON`，链接 `verySL::vsl_blob_store`，包含 `<vsl/blob/store.hpp>`。每个 `finish()` 产生一个独立文件。应用在外层事务中保存完整的 `BlobRef`，其中 `id` 是随机正 63 位整数，`revision` 固定为 1。替换正文会生成新 ID，版本关系由外层管理。

```cpp
vsl::blob::Store store("segments");
auto writer = store.begin();
writer->append(vsl::blob::bytes("hello "));
writer->append(vsl::blob::bytes("world"));
auto reader = writer->finish();
auto ref = reader.ref();
auto reopened = store.open(ref);
auto preview = reopened.read(6, 5);
```

## 区间读取和生命周期

`open` 比较文件长度、56 字节尾部及引用。数据区从偏移 0 开始，每 65,536 字节一块，最后一块按实际长度计算。数据区后依次存放每块的 64 位 FNV-1a，最后是七个小端 64 位字段 `magic=0x0131425356, id, revision, size, hash, block_size, footer_hash`。`hash` 覆盖整段正文，`footer_hash` 覆盖前六个字段。FNV-1a 用来发现意外损坏，不能提供对抗恶意篡改的认证。

一次读取只校验相交块，缓存最近一个已验证块。跨块映射视图仍连续，`ByteView` 自持映射。`read_at` 在遇到损坏时抛异常，调用者应丢弃这次输出。需要全段校验时使用 `verify()`，摘要不符返回 `false`，底层读取和块校验失败会抛异常。

`StoreOptions::max_mapping_bytes` 默认每段 64 MiB。大段完整扫描可能使大量映射页计入 RSS，增大限额适用于稀疏访问。限额针对单段正文，多个同时存活的映射会累积。映射成功即关闭文件句柄。超限、映射失败或 `mmap=false` 时，每个独立打开的段持有一个文件句柄，首次读取分配至多 64 KiB 缓冲。同一 `Reader` 的副本共享这些资源和互斥锁。并发打开大量段须控制句柄数量，文件后端的非空 `try_view` 返回空可选值，`chunks` 按调用者的块大小提供有所有权的缓冲。`max_bytes` 限制单段可写、可打开的正文长度。

## 日志恢复与句柄限制

`open_lazy(ref)` 在恢复时核对引用、长度与尾部，随即关闭文件，仅保留路径、引用和是否可映射。适合日志恢复中需要同时保留大量正文引用的情况，包括禁用映射或文件超过映射上限时。每次非空 `read_at` 临时打开文件，复核尾部并校验相交块，调用结束即释放句柄与缓冲。允许映射时，非空 `try_view` 临时打开并映射文件，成功返回的 `ByteView` 自持映射，可独立于 `Store` 和 `Reader` 存活。禁用或超限时直接返回空可选值。反复小范围读取会重复打开和校验，热点数据可用 `open` 持有读取器。

惰性读取依赖原路径持续存在。宿主须等所有可能引用这些段的 Journal、快照、读取器和视图释放后再离线回收。若提前回收，后续按路径读取会报错。普通 `open` 及其已取得的视图保留原来的回收后读取能力。

## 提交和回收

目录由本模块独占，文件系统应支持本地锁、同目录原子重命名和相应刷盘 API。禁止原地修改或截断正式段，在映射存活时截断可能触发系统异常。写入器自行持有路径和配置，`Store` 可先销毁。写入时增量计算全段与分块摘要，超过 64 KiB 的校验表用 `.sums` 临时文件分批转存。`finish()` 将校验表及尾部追加到 `.part`，同步后在同一目录发布为 `<id>.vsb`。POSIX 采用文件 `fsync`（macOS 为 `F_FULLFSYNC`）及重命名后的目录 `fsync`，Windows 采用 `FlushFileBuffers` 和 `MoveFileExW(MOVEFILE_WRITE_THROUGH)`。Windows 没有对应的独立目录同步步骤。断电保证受本地文件系统和设备缓存语义限制。

先让 `finish()` 成功返回，再提交引用。发布后发生错误或外层事务回滚可能留下完整孤儿段。`list()` 枚举并校验正式文件的元数据，不扫描正文；该结果不能代替外层已提交引用集合。调用者必须串行协调引用发布、读取快照和垃圾回收，在确认没有持久引用、待提交引用或尚未打开的快照引用后，才可调用 `erase(ref)`。该操作核对引用，将文件移到 `.retired` 后尝试删除。已有映射、视图和文件读取器仍可访问。系统推迟删除时，在旧读者释放后调用 `collect_retired()` 重试，返回本次成功删除的数量。目录枚举不提供事务快照。

## 可恢复写入

`stage()` 返回支持 `checkpoint()` 的写入器。检查点同步 `.part` 数据与平台支持的目录元数据，返回描述已写前缀的 `BlobRef`。宿主应持久化此令牌后才确认进度，令牌本身不发布正文。没有检查点的写入器正常销毁时清理临时文件，有检查点时保留 `.part`。进程异常退出后可通过 `pending()` 查看残留 ID，其中也可能包括活动任务。令牌和临时文件须来自同一个受信任的存储目录。

`resume(token)` 独占临时文件，流式重算已确认前缀的摘要和校验表，验证令牌后截掉未确认的尾部，再继续追加。恢复耗时与前缀长度成正比。普通正式段 `open` 不执行这个过程。`discard(id)` 放弃未发布文件，调用方应先核对任务状态。互斥通过 POSIX `flock` 和 Windows 打开共享模式实现，重复恢复与删除在取得所有权前不能改动临时校验表。若进程在发布后退出，先检查正式段，再依据外层事务决定是否采用或回收。

## 验证

```sh
cmake -S . -B build/segments -DVSL_BUILD_TESTS=ON -DVSL_BUILD_BLOB_STORE=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build/segments --target test_blob_store
ctest --test-dir build/segments -R '^vsl_blob_store$' --output-on-failure
build/segments/src/blob_store/test_blob_store --large
```

常规测试覆盖跨块视图、降级读取、回收保活、末块损坏、尾部截断、检查点续写、跨进程互斥和三个阶段的异常退出。崩溃测试使用子进程直接退出，不模拟硬件掉电。可选 `--large` 需要约 1 GiB 临时空间，顺序写入 1 GiB、默认模式读取末尾 512 字节并全文校验，再提高映射限额查看前 512 字节。
