# 窗口 C ABI v1

启用 `VSL_BUILD_WINDOW` 和 `VSL_BUILD_LIVE_C`，链接 `verySL::vsl_window_c`，包含 `<vsl/vsl_window_c.h>`。启用 `VSL_BUILD_STORAGE` 后同一目标还会导出 `VSL_WINDOW_C_HAS_CACHE=1` 并安装 `<vsl/vsl_window_cache_c.h>`。纯 C 项目可用 C11 编译调用方，最终用 C++ 链接器链接静态库。可用 `vsl_window_abi_version()` 核对 `VSL_WINDOW_ABI_VERSION`。

## 调用和所有权

- 每个可变句柄由宿主串行访问。输出句柄使用独立变量，每个成功取得的句柄调用对应的 `destroy` 一次。页面和补发批次独立于源，提取出的 `VslLivePacket` 也可以在销毁批次后继续使用，最后调用 `vsl_live_packet_destroy`。
- 先检查 `VslLiveStatus`。失败时立即读取 `vsl_live_last_error()`，下一次返回状态的调用可改写本线程的消息。再检查 `VslWindowStatus` 或批次中的 `status`。游标过期、身份变化和正文版本过期可以返回 `VSL_LIVE_OK`、具体窗口状态和空句柄。
- `VslLiveString` 和 `VslLiveBytes` 使用显式字节长度，允许内嵌零。输入仅在调用期间借用。记录中的 `text` 借用至源句柄修改或销毁，`reference` 可按值复制。所有记录索引从 0 起。

## 第一页和续传

```c
#include <vsl/vsl_window_c.h>

VslLiveStatus load_tail(const VslTimeline* source, VslWindow* window,
                        VslWindowStatus* status, VslWindowPosition* position) {
    VslWindowPage* page = NULL;
    VslLiveStatus rc = vsl_timeline_latest(source, 50, &page);
    if (rc != VSL_LIVE_OK) return rc;
    rc = vsl_window_merge(window, page, status);
    vsl_window_page_destroy(page);
    if (rc != VSL_LIVE_OK) return rc;
    if (*status == VSL_WINDOW_APPLIED || *status == VSL_WINDOW_DUPLICATE)
        return vsl_window_position(window, position);
    return rc;
}
```

`vsl_timeline_create` 的 `history_bytes` 限制已编码补发历史，`inline_limit` 限制单行内联正文字节。`SIZE_MAX` 允许内联至单行协议上限。多条记录组成的页面仍须满足包大小限制，超限应降低页大小或提前选择更小的内联预算。

`vsl_window_page_info` 提供当前截面的 `position`、`before` 和 `after`。按游标翻页时传给 `vsl_timeline_before` 或 `vsl_timeline_after`，边界键不重复。用 `around` 按 ID 跳转，用 `seek` 按排序键定位。宿主取消请求后直接销毁迟到的页面。

用本地已应用的 `vsl_window_position` 调用 `vsl_timeline_resume`。`interest` 为 `NULL` 时订阅全部变化，指定闭区间时区间外变化返回 `VSL_WINDOW_INVALIDATE`。调用 `vsl_window_batch_info` 检查状态、包数、字节数、`has_more` 和 `required_bytes`。`next` 表示全部包成功应用后的预期位置。按序取包，调用 `vsl_live_packet_bytes`、`vsl_window_page_decode` 和 `vsl_window_merge`。流式输入可用 `vsl_window_decoder_feed`，每次按 `consumed` 前移，空页面表示尚未收齐。断线或解码失败后调用 `vsl_window_decoder_reset`。

- `GAP` 先补齐缺失增量。`STALE` 的旧页可通过 `vsl_timeline_refresh` 重读原范围。
- `EXPIRED` 后使用新截面的页面 `vsl_window_reset`。同修订重叠内容冲突时保留本地状态。宿主验证权威来源后可调用 `vsl_window_reset_authoritative`，传入重置前的预期位置，拒绝并发推进或水位回退。
- `vsl_window_ranges` 和 `vsl_window_gaps` 可先传 `NULL, 0` 查询所需元素个数，返回 `VSL_LIVE_BUFFER_TOO_SMALL` 时按 `required` 分配后重试。只对完整覆盖的闭区间调用 `vsl_window_snapshot`。`vsl_window_page_digest` 可比较同身份同截面同范围的快照。

## 分段正文

记录 `reference.id != 0` 表示外置正文。宿主先按 `reference.bytes` 检查内存预算，再创建 `vsl_window_text_reader_create`。用 `vsl_window_text_reader_progress` 取得下一个字节偏移，调用 `vsl_timeline_read_chunk` 请求净荷，单次最多 `16 MiB - 96` 字节。末块可短于请求值。将完整包传给 `vsl_window_text_reader_append`，乱序返回 `GAP`，相同重传返回 `DUPLICATE`，损坏或版本矛盾返回 `CONFLICT`。源返回 `STALE` 时重新取行并创建新的读取器。

读取器保存完整正文，完成后 `vsl_window_text_reader_text` 返回借用视图，销毁读取器前需复制仍要保留的内容。窗口驻留预算不包含这些读取器。正文块与窗口页面分别路由，校验不能替代身份认证。

## 可选缓存

用 `vsl_window_cache_options_init(&options, sizeof options)` 初始化容量，填写 UTF-8 路径、主机、用户、订阅和权限版本后打开缓存。`store` 的 `slot` 可为负数，`focus` 为 0 或 1。调用成功后检查 `stored`，容量不足、旧页或中止写入可返回 0。`latest`、`load` 和 `read_text` 未命中返回 `VSL_LIVE_NOT_FOUND`。读取正文按 ID、版本、偏移和精确长度匹配。

`store_stream` 同步调用宿主提供的函数，按偏移填满每个目标缓冲后返回 1，返回 0 将回滚整个事务。回调期间禁止重入当前缓存，缓冲区仅在本次回调有效。缓存使用明文 SQLite，身份和权限隔离由宿主维护。`clear` 只清当前命名空间。

## 验证

```sh
cmake -S . -B build/p7-windowc -DVSL_BUILD_TESTS=ON -DVSL_BUILD_WINDOW=ON -DVSL_BUILD_LIVE_C=ON -DVSL_BUILD_STORAGE=ON
cmake --build build/p7-windowc --target test_window_c
ctest --test-dir build/p7-windowc -R '^vsl_window_c$' --output-on-failure
```

在另一个构建目录使用 `-DVSL_BUILD_STORAGE=OFF` 可独立验证无 SQLite 的基础绑定。
