# Memo单标量哈希复用

2026-12-16，基于`011b009f679`。P1共同规划成本局部门通过，整体专项继续。

## 机制与设计边界

检索原RemapInputBindings、LogicalOperatorVisitor::GetProjectionMap及NativeOperatorSnapshot复制实现后，将原FILTER冻结读取扩到单输入PROJECTION/AGGREGATE：后两者没有输入projection map，归一化仅重映射标量绑定。每次仍逐列证明原输入绑定等于当前bindings[slots[i]]；FILTER保留投影索引范围校验。证明失败仍复制/重映射，不改变哈希值、完整判等或异常校验。

在此基础上，仅当归一化结果就是原冻结算子且只有一个标量根时，在该GroupExpression内保存原标量哈希及可交换性。snapshot只在新节点构建时赋值，已有冻结快照不改写；每次使用仍先证明输入映射。来源、occurrence、子组及算子参数每次重新组合，多个标量根或重映射后的临时副本仍按原算法计算。原完整参数/输出判等、候选资格、成本、搜索预算和默认值均保持；没有更改存储模型或持久格式。

复用字段随Memo退休，不增加表达式owner、全局缓存或失效框架。Windows实测字段24B/节点，当前256槽为6144B、Native39槽为936B；默认逻辑/物理各100000节点，字段存储上界约4.8MB/Memo，另有插入中临时节点。此为字段容量，不是RSS或完整Memo大小；并发Memo按各自节点数累计。原节点硬上限不变。复用既有DEBUG Profiler，kind6/7只计计算/命中次数，elapsed为0，不增加关闭日志时的时钟调用。

## 验证与证据

证据根`F:/db_test_data/storage_tuning_20261213/evidence/operator_hash_20261216a`，`analyze.py`与`summary.json`复算结果、候选、源码/模块和只读数据SHA。A为上一轮filter_hash的final_integrated_image，B为本轮cached_image，均在F盘运行。candidate_image保存单独扩展投影/聚合的中间原型，不冒充最终B。

实际Rocks CBO OR/IN重映射1977→1601，Native161→121；最终单标量173次计算、379次复用。工作量33206/37905、组58、表达式256、上下文50保持。四查询完整候选/成本/选择CSV与原版本逐字节相同；含NULL IN另由实际SQL及模型核验覆盖。

最终15项定向/9秒/0skip，覆盖Rocks编译谓词、PK冻结及完整搜索，原生物理选择、下推、CSE/AVG、固定关系、过滤区域、NULL/异常规则、原生聚合改写、perfect/partitioned aggregate和join输出元数据。24项实际RBO/CBO SQL、三版本各15项诊断及正常ABBA均精确且冻结通过。六目标构建先后56.327、85.323、52.048秒，最后一次显式固定可交换性判断先于标量Hash的求值顺序。核心C++ OFF、Linux未测；未跑全套、sanitizer、容量或600秒窗口。

正常ABBA每case两次预热/八次正式，共640计时、1600行精确输出，中位ms按OR/点查/非PK/IN/含NULL IN排序：

| 承载/模式 | A1 | B1 | B2 | A2 |
| --- | --- | --- | --- | --- |
| Rocks CBO | 41.5/7/7/154.5/161 | 38/6/7/131/130.5 | 38/6/7/132/131.5 | 41/7/7/154/152.5 |
| Native CBO | 7/3/4/28/28 | 7/3/4/27/27 | 7/3/4/27/27 | 8/3/4/28/28 |
| Rocks RBO | 1/1/4/3/3 | 1/1/4/3/3 | 1/1/4/3/3 | 1/1/4/3/3 |
| Native RBO | 1/1/2/3/3 | 1/1/2/3/3 | 1/1/2/3/3 | 1/1/2/3/3 |

既有shell `.timer`还输出user/sys，复用原F盘CLI runner解析这些字段，执行方式不变。Windows实现使用[GetProcessTimes](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-getprocesstimes)，为查询窗口全进程线程CPU，包含规划/执行/输出，不是CBO独占CPU；原始stdout保留。八次正式查询窗口CPU累计ms如下：

| Rocks CBO | A1 | B1 | B2 | A2 |
| --- | ---: | ---: | ---: | ---: |
| IN | 1343.750 | 1031.250 | 1078.125 | 1265.625 |
| 含NULL IN | 1328.125 | 1078.125 | 1031.250 | 1171.875 |
| OR | 390.625 | 296.875 | 343.750 | 343.750 |

IN墙钟约154→131–132ms，两次B的墙钟及CPU均低于两次A；含NULL IN亦同方向。OR墙钟下降，但B2 CPU与A2相同。短窗口CPU有15.625ms粒度，非PK B1 CPU93.75ms对A的62.5/78.125ms反向完整保留，不宣称所有指标零增长、同步写ACK收益或整体对齐。当前只是32768行只读热态小档，不外推冷态、容量或并发。

## 原型与剩余事项

单独扩展投影/聚合虽减少复制，但首轮正常ABBA B2慢化且控制漂移，未独立验收稳定性能。后续临时全进程CPU探针包含启动/预热/退出，不能冒充查询CPU；已从活动runner删除，原版本、原始run及native_cpu_windows.json继续留证。最终runner只保留原生shell CPU字段解析，24项自检通过。最终缓存机制与原型分开归档，没有覆盖失败或反向证据。

下一继续Memo候选发布、其余归一化与反复原生pushdown成本；P0原64.419秒无ACK公平性失败、容量/长期维护，以及非PK条件聚合、DML共同供数和其他P1/P2仍开放。不裁合法候选、不放宽预算/提交护栏、不重复长跑求绿。

## 共享分支集成

本切片`bcf3a551a7e`后审查并合并远端三项聚合统计恢复/COALESCE压实更新至`6ebb9a57cf5`，合并点`4b21fd2fe06`。统计改写持有片段及表达式副本，不改原Memo冻结快照。六目标实际18步/94.580秒；`memo_single_hash_integrated_green_01`15项/9秒/0skip、`integrated_cli_01`24项RBO/CBO实际SQL、`integrated_sql_01`五项CBO诊断冻结通过。完整搜索CSV、五查询模型及八类Memo调用计数均与候选相同，OR/IN仍1601次重映射、173次计算/379次复用。`integrated_image`另存模块及涉及源码，`verify_integration.py`/`integration_summary.json`核验源码/模块、外部只读数据及上述一致性。未重跑性能ABBA或长窗，旧性能仍归原cached_image。
