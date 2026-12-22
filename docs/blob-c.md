# Blob C 接口

启用 `VSL_BUILD_LIVE_C`，链接 `verySL::vsl_blob_c`，在 C11 源文件中包含 `<vsl/vsl_blob_c.h>`。目标传递下表中的功能宏。可以用 `vsl_blob_abi_version()` 与 `VSL_BLOB_ABI_VERSION` 比较版本。所有状态沿用 `VslLiveStatus`，失败时可立即调用 `vsl_live_last_error()` 读取当前线程的诊断。

| 编译条件 | 可用入口 |
| --- | --- |
| 基础 | 内存、Live 副本、Packet、Reader、Writer、View、批量预取（`prefetch`） |
| `VSL_BLOB_C_HAS_STORE` | 不可变分段、按需映射、断点续写 |
| `VSL_BLOB_C_HAS_STORAGE` | 带分段目录的持久发布端和副本 |
| `VSL_BLOB_C_HAS_WINDOW` | Timeline 正文快照、窗口传输分块、块清单增量同步（`block_manifest`/`sync_blocks`） |
| `VSL_BLOB_C_HAS_CACHE` | Window Cache 正文存取 |

## 读取和保活

偏移、长度都是字节数。`VslLiveBytes` 允许内嵌零，字符串无需尾零。`vsl_blob_reader_from_bytes` 复制输入，之后调用方可立即修改原缓冲。`read_at` 要求整个请求落在范围内，末尾只允许零长度。返回失败时丢弃该次输出缓冲。`vsl_blob_reader_verify` 以指定的非零块大小遍历并比对哈希，需同时检查状态和 `valid`。

`try_view` 成功且输出非空时，可以直接读连续区间。成功且输出为空时，用 `read_at` 回退。遇到错误直接上报，以免跳过损坏或边界检查。下面的函数读取两个字节，调用方将结果复制到自己的缓冲区。

```c
#include <vsl/vsl_blob_c.h>
#include <string.h>

VslLiveStatus read_pair(const VslBlobReader* reader, uint64_t offset, uint8_t dst[2]) {
    VslBlobView* v = NULL;
    VslLiveStatus status = vsl_blob_reader_try_view(reader, offset, 2, &v);
    if (status != VSL_LIVE_OK) return status;
    if (!v) return vsl_blob_reader_read_at(reader, offset, dst, 2);
    VslLiveBytes bytes;
    status = vsl_blob_view_bytes(v, &bytes);
    if (status == VSL_LIVE_OK) memcpy(dst, bytes.data, bytes.size);
    vsl_blob_view_destroy(v);
    return status;
}
```

每个成功创建的句柄都由调用方独立销毁，构造失败时输出句柄清空。`vsl_blob_view_slice` 的结果独立保活，可以立即销毁父 View 和 Reader。`vsl_blob_view_from_packet` 同样允许原 Packet 被销毁。`vsl_blob_view_bytes` 返回的指针只借用到对应 View 销毁。串行访问每个句柄，销毁时保证没有未完成的调用。

`vsl_blob_reader_from_replica` 接受 `vsl_live_replica_view` 或 `vsl_storage_replica_view` 的借用句柄。借用只需持续到创建 Reader 的调用结束。返回的 Reader 捕获当时的已应用内容，后续更新或销毁副本不影响它。持久发布端用 `vsl_blob_reader_from_publisher`。原有 `get` 的短期借用规则保持不变。

## 写入和恢复

1. 内存写入用 `vsl_blob_writer_memory` 设置字节上限。文件写入用 `vsl_blob_store_open` 指定 UTF-8 目录，再用 `vsl_blob_store_begin`。选项传 `NULL` 使用默认值，或先调用 `vsl_blob_store_options_init`。`max_bytes` 限制单个分段，`use_mmap` 和 `max_mapping_bytes` 控制映射。映射不可用时可按区间读。
2. 循环调用 `vsl_blob_writer_append`。每次返回后可复用输入缓冲。`vsl_blob_writer_size` 报告当前进度。文件 Writer 可在 Store 销毁后独立继续写入。
3. `vsl_blob_writer_finish` 返回 Reader。进入底层提交后，成功或失败都应销毁 Writer。需要持久引用时，从 `vsl_blob_reader_ref` 保存已提交文件的 `id`、`revision`、`size`、`hash`，重开同一目录后传给 `vsl_blob_store_reader`。内存、缓存及其他来源的引用没有跨目录重开保证。哈希用于完整性检查，不能提供身份认证。
4. 分段文件保持不可变。清理时先移除所有持久引用，包括仍可恢复的旧检查点，再调用 `vsl_blob_store_erase`。宿主负责协调不同使用者，不能直接改写、截断映射中的文件。

需要断点续写时，改用 `vsl_blob_store_stage`。调用 `vsl_blob_writer_checkpoint` 后由宿主持久保存整个前缀引用，再确认已接收字节数。销毁旧 Writer 后可用 `vsl_blob_store_resume` 校验此前缀，舍弃尚未确认的尾部，从 `prefix.size` 继续。放弃时销毁 Writer 并用 `vsl_blob_store_discard` 删除暂存。前缀引用仅用于恢复，发布后应保存最终 Reader 的引用。

持久副本和发布端可用 `vsl_blob_storage_replica_open`、`vsl_blob_storage_publisher_open` 传入分段库、非零外置阈值和 `verify`。外置发生在写本地检查点时。重启时使用原目录，`verify=0` 允许按块延迟检查，`verify=1` 打开时完整校验。创建成功后可销毁 Store 句柄。存储维护和销毁仍使用 Storage C 接口。

## 窗口与缓存

`vsl_blob_timeline_append` 和 `vsl_blob_timeline_revise` 接收 Reader。`vsl_blob_reader_from_timeline` 返回修订时的快照。跨端传输时，用 `vsl_blob_writer_bind_window` 把空 Writer 或已恢复的文件 Writer 绑定到 `VslWindowTextRef`，再把 `vsl_timeline_read_chunk` 的 Packet 字节交给 `vsl_blob_writer_append_window`。断点令牌须与原窗口引用配对保存。恢复会重新核验前缀，早于恢复点的完整旧包返回 Stale。每步检查返回值和 `VslWindowStatus`，通过 `vsl_blob_writer_size` 获取下次请求偏移。重复包不增加长度。仅收齐后才能完成，此前调用 `finish` 会失败且保留接收状态。绑定后不能混入普通 `append`。

`vsl_blob_cache_store` 额外返回 `stored` 表示是否已纳入预算。`vsl_blob_reader_from_cache` 按记录 ID 和修订号获取快照，未命中返回 `VSL_LIVE_NOT_FOUND`。文件缓存 Reader 可保留 SQLite 读事务，清理缓存或销毁原句柄后仍可读。及时销毁快照以释放旧页。

## 批量预取与块清单同步

- `vsl_blob_reader_prefetch` 按优先级和 `gap` 合并相邻读取区间（总字节不超过 `budget`），返回与请求等长的 `VslBlobView*` 数组（调用方逐个销毁）及实际读取次数和字节数。
- `vsl_blob_timeline_block_manifest` 为 `VslWindowTextRef` 生成固定 64 KiB（`content_defined=0`）或内容定义分块（`content_defined=1`）清单；客户端调用 `vsl_blob_sync_blocks` 复用本地 `cached` 命中块，仅通过 `VslBlobFetchChunk` 回调拉取缺失块（总缺失不超过 `max_missing`）并校验完整性。
