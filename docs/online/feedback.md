# 操作回执与本地预测

网络 ACK 表示某个副本已经收到并应用某个版本。它不携带请求身份，单凭 ACK 无法判断某次操作是否执行。操作回执由权威写者产生，经宿主自己的通道返回。预测只改变本地显示，既不提交操作，也不改变 [Live 的帧、摘要和 ACK](layer-sync.md)。读者、回放端和写者可以完全关闭预测。

## 接入

同时启用 `VSL_BUILD_LIVE_C=ON` 和 `VSL_BUILD_PREDICTION=ON`，链接 `verySL::vsl_prediction_c` 并包含 `<vsl/vsl_prediction_c.h>`。只有从文本构造基础模型的应用才需要额外链接 `verySL::vsl_c`。完整 C11 调用见 [test_prediction_c.c](../../tests/c/test_prediction_c.c)。

1. 创建 `VslPredictions`，接收初始检查点。从 `vsl_live_replica_ack` 取得 `stream`、`expected_epoch` 和 `expected_revision`，配上非零的 `request_id`。提交时三个基线字段必须与本地副本完全一致。宿主将同一份身份和操作一起交给权威写者。
2. 调用 `vsl_predictions_predict` 提交一次按稳定实例 ID 和字段名的绝对赋值。支持整数、浮点数和字符串，类型须与权威值一致。`vsl_predictions_get` 读取最后一条仍生效的匹配预测，`vsl_live_replica_get` 始终读取权威值。列表、外部任务和追加操作不在预测范围内。
3. 收到操作回执时，把原请求和 `VslPredictionReceipt` 传给 `vsl_predictions_resolve`。每次成功应用增量、重置或装载检查点后，先 `vsl_predictions_reconcile` 再读预测视图。权威帧和回执可任意先后到达。
4. 用 `vsl_predictions_result` 按请求查询，或 `count` 和 `at` 按提交顺序枚举。检查 `active` 判断是否仍叠加显示。处理完终态后调用 `vsl_predictions_forget`，后续索引会移动。调用方应限制在途请求和保留结果数量。

```c
VslPredictionRequest req = {sizeof(req), VSL_PREDICTION_VERSION,
                            request_id, ack.stream, ack.epoch, ack.revision};
VslPredictionReceipt applied = {sizeof(applied), VSL_PREDICTION_VERSION,
                                VSL_PREDICTION_APPLIED, 0, revision, cursor};
VslPredictionResult result = {0};
result.struct_size = sizeof(result);
result.version = VSL_PREDICTION_VERSION;
VslLiveStatus status = vsl_predictions_resolve(predictions, replica, &req, &applied);
if (status == VSL_LIVE_OK)
    status = vsl_predictions_result(predictions, request_id, &result);
```

## 共用普通副本和持久副本

用 `vsl_live_replica_view` 或 `vsl_storage_replica_view` 借用 `const VslReplicaView*`。两者都指向副本当前已应用状态，安装检查点或接收增量后可以继续使用。视图随副本销毁失效，重新打开后须重新取得。所有访问与副本修改、销毁串行执行。预测句柄不保留视图。仅使用普通副本时无需链接存储库。持久副本需要额外链接 `verySL::vsl_storage_c` 并包含 `<vsl/vsl_storage_c.h>`。

```c
const VslReplicaView* view = vsl_storage_replica_view(replica);
VslLiveAck ack;
VslLiveStatus status = vsl_replica_view_ack(view, &ack);
if (status != VSL_LIVE_OK) return status;
VslPredictionRequest req = {sizeof(req), VSL_PREDICTION_VERSION,
                            request_id, ack.stream, ack.epoch, ack.revision};
return vsl_predictions_predict_view(predictions, view, &req, id, field, value);
```

用 `vsl_predictions_resolve_view` 处理回执、`vsl_predictions_reconcile_view` 对齐权威位置、`vsl_predictions_get_view` 读取叠加值。持久化接收失败时，`received_ack` 可能领先于已应用位置。预测只根据已应用位置结束，宿主无需维护第二份副本。旧版普通副本入口仍可使用。

## 状态与冲突

| 状态 | 显示行为 |
|---|---|
| Pending | 本地已提交，尚无操作回执。 |
| Accepted | 写者已接收请求。即使副本继续前进，也要等待执行结果。 |
| Applied | 写者已提交。目标修订和游标必须都大于提交基线。副本到达该修订且游标相等，或修订和游标都已越过目标，才移除预测。 |
| Rejected、Superseded、Expired | 立即撤掉对应请求。超时由宿主决定并显式传入 Expired。 |
| Conflict | 立即撤掉。`reason_code` 保留业务码，`conflict_reason` 区分写者冲突、换代、实例或字段消失、类型改变、修订与游标不一致。 |

例如在修订 10 提交，收到 Applied 指向修订 12、游标 90，修订 11 时仍保留预测。若直接收到修订 13、游标 95 的检查点，也可结束预测。即使写者修正了预测值，结束时仍以最新权威值为准。若多次编辑同一字段，写者应明确标记被后续操作取代的请求。请求号的数值顺序不代表提交顺序。

同一请求的相同回执可重放，迟到的 Accepted 不会倒退状态。身份不匹配或互相矛盾的终态会报错，已因本地冲突失效的预测不会被迟到回执复活。忘记后收到旧回执返回 `VSL_LIVE_NOT_FOUND`。同一世代内禁止复用实例 ID，仍可能收到旧回执的请求 ID 也不能复用。

## 权威端与去重

写者在串行提交边界检查身份和预期世代、修订，基线不匹配时可返回 Conflict。需要防止重试重复执行时，应先按调用方身份、流、世代和请求号查重，并核对原始参数。重复请求返回原回执。执行成功后使用实际提交的修订和来源游标生成 Applied。

仅做本地展示无需独立去重存储。跨重连、重启或外部副作用的幂等保证需要权威端持久去重，已有业务事务或日志可原子记录请求和结果时可直接复用。否则需持久化去重表并协调操作提交与回执记录，重试窗口内保留结果。客户端记录随句柄销毁而消失，不能提供服务端恰好一次执行保证。

## ABI 与生命周期

所有扩展结构都由调用方填写 `struct_size` 和 `version`，兼容更长的同版本结构。状态、原因和 `active` 使用 32 位字段，身份、修订、游标和枚举索引使用 64 位字段。结构体在进程内传递，宿主自行定义跨进程序列化。

每个句柄配合一个副本串行使用，不持有副本指针。字段名和字符串赋值在提交时复制，读取返回的文本借用至该预测句柄下次成功读取或销毁。按字节长度使用，跨调用长期持有时先复制。`vsl_predictions_destroy` 接受空指针。异常由 Live C 边界转换成 `VslLiveStatus`，错误诊断通过 `vsl_live_last_error()` 取得，在本线程下一次返回状态的调用前复制。
