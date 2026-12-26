# 窗口化集合

`VSL_BUILD_WINDOW=ON` 启用 C++20 静态库 `verySL::vsl_window`。只用标准库，按需链接。权威侧保留有序记录和有限补发历史，设备侧只持有自己加载的范围。宿主决定访问范围、读写调度、可丢弃的临时内容和外部存储。

## 选用哪种集合

- 对需要插入、重排、跨列表移动的对象使用 [Live](layer-sync.md) 的 `Splice` 和 `Move`。已有 `ChangeSet` 处理结构事务、字段覆盖和共享 Schema，完整 `Replica` 验证全状态摘要。
- `Timeline` 处理追加为主的投影，同一生命周期内排序键不可变，支持同 ID 修订、按偏移追加正文和删除。投影结果以字节串放入 `Record::text`，超过内联阈值时通过 `Record::reference` 按需加载。需要完整结构事务、共享字段块和预测时，继续用 Live 管理该对象，窗口只承载索引和摘要。两者没有隐含的跨流原子提交。

## 首屏、翻页和追尾

```cpp
#include <vsl/window/window.hpp>
using namespace vsl::window;

void example() {
    Identity identity{1, 2, 3, 4, 5};
    Timeline source(identity);
    for (Number i = 1; i <= 100; ++i) source.append(1000 + i, i, "data", i * 10);
    auto first = source.latest(50);
    auto sub = source.follow_tail(first);
    Window device(identity, {150, 1024 * 1024});
    device.merge(decode(*encode(first)));
    device.pin(first.records.front().id);
    Request older{first.before(), 50, false};
    auto pending = older.fetch(source);
    source.append(1101, 101, "new", 1020);
    auto batch = source.resume(sub, 16384, 8);
    for (const auto& packet : batch.packets) device.merge(decode(*packet));
    if (device.merge(older, pending) == Status::Stale)
        device.merge(older, source.refresh(pending));
    device.unpin();
    device.reset(source.latest(50));
}
```

示例使用固定输入。实际接收端逐次判断返回值，只有应用成功才能推进确认位置。对同一 `Timeline` 的发布和读取由宿主串行化，多个只读调用可并发。`Window` 的读写、请求取消也由宿主串行化。页拥有自己的数据。`find`、`records` 和 `read_text` 借用源内存，在下次修改或销毁之前使用。

| 字段 | 约束 |
| --- | --- |
| `Identity` | 集合、epoch、排序规则版本、权限范围版本、基线版本。集合和 epoch 非零。宿主更改权限或 Schema 时更新对应版本，重新建立窗口和缓存命名空间。 |
| `Record::id` | 稳定非零 ID，同一代内即使撤回也不得复用。 |
| `Record::order` | 严格递增的非零 64 位键。可用逻辑时间和同时间序号生成，过去的键永不回填。 |
| `revision` | 每次发布推进一次。行携带最后修改修订，页面携带读取时的集合修订。 |
| `source` | 来源处理水位，可重复或跳跃，不可回退。无投影变化的处理进度由宿主独立保存。 |
| `tail` | 已分配的最大排序键，删除尾项也不会回退。 |
| `Cursor` | 绑定身份、读页修订、分页边界键。`before` 和 `after` 都排除边界。 |
| `Subscription` | 身份、修订、来源水位和尾键。`Window::position()` 表示已应用位置，持久化确认须另行完成。 |

`latest(n)` 逆向取末尾 n 项，`around(id, left, right)` 按 ID 跳转，`seek(key, left, right)` 选第一个不小于指定键的记录，超出末尾则选最后一条。每页按升序返回。`before` 和 `after` 的数量必须为正，返回空页时停止翻页。游标绑定旧键，因此删除原锚点后仍可翻页。`expire_before(revision)` 使更早的页游标失效并裁剪补发队列。普通队列淘汰不会废除按键分页能力。错误身份、历史过期和未来游标分别通过 `CursorError::status` 或 `Batch::status` 返回。

## 一致性与失效

1. `latest` 返回读取截面的订阅位置。始终用 `follow_tail(first)` 或 `first.position()`，即使数据在传输期间发生变化也可以从这个截面补发。无参 `follow_tail()` 只表示调用时刻的头部。
2. 第一个快照建立截面。后续增量逐修订应用，未加载范围的修订和删除无需为每个对象保存墓碑。窗口中已加载范围随增量推进，旧页返回 `Stale`。用 `refresh(old)` 在新截面重新读取原闭区间，可包含空结果。持续发布时可暂存后续增量，先应用读页截面之前的增量、再合并页面、最后排空暂存队列。
3. 超前快照或跳号增量返回 `Gap`。从 `position()` 补发后重试。过期返回 `Expired`，可通过 `reset(latest(n))` 直接换成新尾窗，或 `reset(around(...))` 跳回原视口。重置丢弃其他范围，不接受水位回退。集合、排序、权限、基线或 epoch 变化时由宿主验证新权威身份并创建新窗口。
4. 相同截面的重复页合并返回 `Duplicate`。普通 `merge` 和 `reset` 在同一修订下都要求位置相同，并校验重叠范围内的 ID、排序、内容或引用、修订和已知空位，矛盾返回 `Conflict`。一致的 `reset` 仍替换整个视口并返回 `Applied`。增量重传对仍驻留的行检查相同修订和内容。协议要求权威端在同一身份和修订下给出唯一结果。若发布历史出现分叉，切换 epoch 或基线，丢弃旧范围。
5. `ranges()` 给出已知闭区间的并集，包含已确认不存在的键。`gaps()` 是 `[1,tail]` 内未加载或已失效的区间。`complete()` 表示无缺口。`snapshot(range)` 只允许截取完整覆盖的范围。双方按相同身份、修订、水位和闭区间比较 `digest(snapshot)`，摘要包含区间内按序排列的每条记录，不能拿全量 Live Ack 与局部副本比较。

修复错误的本地内容时，宿主先保存 `expected = window.position()`，认证快照来源并核实对应历史，再显式调用 `window.reset_authoritative(page, expected)`。当前位置与 `expected` 不符时返回 `Conflict`。该入口仅允许覆盖同位置的内容冲突，仍检查身份、页结构、预算和水位，拒绝同修订改动来源水位或尾键。`expected` 不包含内容摘要，宿主须串行处理同位置修复，丢弃该位置上失效的缓存和下载任务。校验失败保留原窗口。

## 预算、缓存与传输

`Limits` 分别约束驻留记录数和计费字节。`resident_bytes()` 按行计入字符串容量、两个索引节点和区间元数据的估计开销，不含对象固定大小、分配器额外开销、临时页、解码缓冲及异步队列。单条记录超预算时快照合并返回 `BudgetExceeded`，增量无法保留的行成为缺口，调用者按 `ranges()` 确认实际覆盖。默认从最旧端淘汰。`pin(id)` 按排序键距离优先保留视口和邻近内容，`unpin()` 回到追尾策略。`evict(page.coverage)` 主动丢弃一页。`Request::cancel()` 可在投递前或回包后取消，`merge(request,page)` 忽略取消的回包。网络层自行取消传输。

离线缓存可保存 `encode(window.snapshot(range))`，同时保存身份、范围、订阅位置及校验。重开时用同一截面的有效页初始化窗口，再从该位置补发。不同截面先各自补到一致位置，或按范围重新获取。缓存状态与水位需要原子持久化，权限、用户和命名空间由宿主隔离。窗口库无文件访问。

`resume(sub, max_bytes, max_packets, interest)` 按完整包计预算。返回 `next` 是预期发送终点，`has_more` 指示剩余数据。首包放不下返回 `BudgetExceeded` 和 `required_bytes`。若需 16 KiB 或 48 KiB 传输块，可为单包分配足够的队列额度，再切片发送。`SharedPacket` 是只读共享所有权，允许多订阅者共享同一次增量编码，直至异步发送完成。相同快照也可由宿主编码一次分发。默认历史预算 4 MiB，按已编码字节计，不含队列节点和发送端未释放的引用。单包超过历史预算时旧订阅必须刷新。

指定兴趣闭区间时，范围外更新只发送带键和水位的 `Invalidate`，使对应键成为缺口。它仍暴露时序及排序键，只适合已授权的同一投影。权限隔离须在建立投影时完成，`scope` 和兴趣过滤不提供认证。物理连接切换不改变订阅位置。不同逻辑流的包由宿主分帧复用，靠身份路由。

`VSW1` 使用小端序。固定开销 109 字节，包括魔数、32 位总长、单字节种类、五个身份值、三个水位、两个闭区间端点、字节偏移、32 位行数和末尾 FNV-1a 64 校验。每行三个 64 位整数、32 位字节数和原始数据。单包最多 16 MiB、262144 条。`decode` 要求完整包，`Decoder::feed(span&)` 消费至多一个包并保留剩余输入，断线时丢弃未完成的包。损坏、计数或长度非法抛出异常。校验只能检测意外损坏，宿主负责认证。

## 大正文与按版本恢复

`Timeline(identity, history_bytes, inline_limit)` 的第三个参数控制每行最大内联字节数。默认上限取单行可编码容量，即 16 MiB 减 137 字节，更大配置也会被限制到该值。设为零可外置所有非空正文。`append`、`revise` 和 `append_text` 都按同一规则选择表示方式。多行合计仍需满足单包上限，宿主可根据页大小降低阈值或减少条数。保持阈值在同一投影生命周期内不变。

`append_text` 以当前字节长度验证偏移，允许 UTF-8 跨块和内嵌零字节。`read_text` 可借用两种表示的正文区间。内联追加发送 `AppendText`。跨过阈值时计算全文摘要，向已订阅窗口发送含引用的 `Revise`。之后追加仅对新增字节续算摘要并发布新版引用。正文缩短后可重新内联。权威端仍在内存中持有当前正文，删除和覆盖后旧版本不可再请求。

外置行的 `text` 为空，`reference` 绑定集合身份、行 ID、行修订、总字节数和 FNV-1a 64 全文摘要。窗口或缓存的快照只保存引用。`Window::complete()` 表示索引范围已覆盖，正文下载进度由 `TextReader` 单独维护。需要断网访问时，宿主按完整引用缓存已验证正文并实施权限隔离。

```cpp
Timeline source({1, 2, 3, 4, 5}, 4 * 1024 * 1024, 4096);
source.append(1, 1, std::string(1024 * 1024, 'x'), 1);
auto page = decode(*encode(source.latest(1)));
auto ref = page.records.front().reference.value();
TextReader reader(ref);
while (!reader.complete()) {
    auto packet = source.read_chunk(ref, reader.offset(), 48 * 1024 - TextReader::overhead);
    if (reader.append(*packet) != Status::Applied) throw std::runtime_error("text recovery failed");
}
auto body = reader.text();
```

`read_chunk` 的 `count` 指净荷上限，范围为 1 到 `max_packet_bytes - TextReader::overhead`，末块按剩余长度截断。行删除或修订推进后抛出 `CursorError(Status::Stale)`，应重新获取引用。接收端先根据 `ref.bytes` 控制资源预算，`TextReader` 随接收进度累积整篇正文。重复且字节匹配的已收区间返回 `Duplicate`，跳过当前偏移返回 `Gap`，损坏、混版或最终摘要不匹配返回 `Conflict`。失败不推进偏移。断线后保留接收器并从 `offset()` 续传。全文摘要不匹配时丢弃整次下载并重新核对来源。`text()` 仅在完成后可用，视图借用接收器内存。展示前再次核对驻留行的 `reference`，避免覆盖较新的正文。

仅含内联行的页沿用 `VSW1`。含引用的页使用 `VSW2`，行长度字段 `0xffffffff` 表示随后为两个 64 位整数，依次为总长度和摘要，身份和行版本从页头与行头取得。两种格式共用 `Decoder`。正文块独立采用 `VWT1`，小端序，依次编码魔数、32 位总长、五个身份值、行 ID、行修订、总长度、全文摘要、字节偏移、净荷和 64 位包校验，固定开销 96 字节。旧版客户端仅能读取 `VSW1`，宿主启用引用前应确认双方支持。校验不提供认证。

## 复杂度与验证

权威端使用顺序树与 ID 索引，按键定位和翻页 `O(log N + K)`，末尾读取 `O(K)`，另加返回正文复制量。`Timeline::erase` 刻意保留已删除 ID 索引以防止旧 ID 被复用（确保历史游标与补发语义单调一致），因此权威内存随累计身份数、当前正文和补发预算增长。需要与 `vsl::live::SyncPolicy` 协同水位线时，可按需包含 [`policy_bridge.hpp`](../../src/window/include/vsl/window/policy_bridge.hpp)（零额外链接依赖），通过 `watermark_of` / `check_watermark` 将 `Subscription`、`Page` 或 `Cursor` 映射到 `vsl::live::StateWatermark`。窗口端有序行及 ID 树、已知区间和局部内容随驻留范围增长。行查找 `O(log W)`，区间数组插删最坏 `O(R)`，其中 W 为驻留条数，R 为不连续区间数。单次请求的峰值还包括返回页，宿主需要限制单页数量和内容体积。

```sh
cmake -S . -B build/agent-window -DVSL_BUILD_TESTS=ON -DVSL_BUILD_WINDOW=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build/agent-window --config Release --target test_window
ctest --test-dir build/agent-window -C Release -R '^vsl_window$' --output-on-failure
```

本机 macOS arm64 的 Release、Clang ASan 与 UBSan 通过。测试建立百万条独立权威对照，首屏 50 条，连续向前 100 页，每页期间追加并从两个窗口并发读取共享增量。还验证了 3000 轮稀疏键操作、删改、过滤、淘汰、重载、错序页、同版重置、混版分块和摘要错误。32 MiB 累计追加与 128 MiB 直接写入均以 153 字节单行快照初始化空窗口，再按每包最多 48 KiB 恢复全文并比较字节。未在 Windows 和 Linux 实机验证。该测试未模拟网络认证或进程重启，持久化路径由独立缓存与存储模块验证。
