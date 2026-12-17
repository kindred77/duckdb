# DML 暂存阶段画像

2026-12-17 [宽表 UPDATE 剖析隔离及新基线](累计Delta写入阶段画像.md#宽表-update-剖析隔离及新基线)已更正 compare / cpu 两种模式。此前使用上述模式的 stage 墙钟含剖析开销，按原口径保留。后续普通执行以修正后的冻结镜像为准。

2026-12-16；P1-1，进行中。保持已确认迁移模型、原预算、完整校验、重绑定、sync ACK及UNKNOWN合同。

原同SQL/PREPARE小档的单列128行UPDATE，直接Stage中位Rocks/Native为8.270/2.170ms；首次诊断UPDATE算子4.502/0.112ms、source约1.469/0.045ms。历史模块身份绑定private_wide_compare_green_01，不能当最新版本收益。Delta七段合并诊断来自全列同值场景，不能直接解释本单列差距。

复用StageData、StageGroupData、原Logger DEBUG和既有8192行/19列compare夹具。记录StageData校验、目标解析、分组暂存；组内再分前置准备、目标处理、synopsis、Delta、收尾。分段墙钟可嵌套，不相加冒充CPU，不用正常SQL减某段猜阻塞。DEBUG关闭不取时钟/格式化，不新增生产开关或持久指标。

只扩测试可选环境值以在原四case、Rocks/Native SQL与PREPARE对照窗口开启日志，窗口后导出；保持原全列对拍、affected rows、旧快照、rewrite/reopen及320条窗口。日志计时不当正常性能，逐调用CPU量化限制保持。先冻结最新源码/driver/六模块，一次compare小档加Stage、partial及原同值相邻门；没有算法变化，不跑容量、600秒或全领域，不重复旧ABBA。证据和运行数据均放F:/db_test_data/storage_tuning_20261213。

检索复用原DEBUG Delta七阶段与同模块提交PerfContext、现有Profiler及CSV导出；缺口是它们没有区分StageData的输入/解析和组内synopsis，故补已有入口局部计时，不新增第二套执行框架。H=1/H>1均为本地同步暂存诊断，不增加跨节点协议。结果待实测，P0公平性/容量、P1非主键表条件聚合和P2其余队列保持。

## 本次结果

证据根evidence/dml_stage_phases_20261216a，原始run为dml_stage_phases_01；diagnostic_image保存源码、六模块、cache及SHA，analyze.py与summary.json可复算。两次六目标构建均9步成功，54.556/55.942秒；第二次仅恢复两个无关格式化改动，最终身份另存。4项42秒、0skip、冻结通过：原wide compare完整生命周期、staged contract、同值Delta及scan预算。保留320条原对照窗口、8次编译及16份画像；新日志80个group、80个batch、1100个列合并事件逐项核验，四case×两条Rocks路径×10轮，排除前两轮后各8个诊断样本。Native路径仍按原SQL/PREPARE对照，不制造不存在的存储内部分段。

固定顺序、DEBUG开启并有嵌套日志开销；只用于定位，不是版本ABBA、独占CPU或正常性能验收。分段定义：

| 事件 | p0 | p1 | p2 | p3 | p4 |
| --- | --- | --- | --- | --- | --- |
| batch | 输入/UTF8/策略/触碰tablet | PK/目标解析与身份检查 | 分组暂存（包含group） | 未用，0 | 未用，0 |
| group | 元数据/列/预算/PK准备 | 逐目标及INSERT/DELETE处理 | DirtySynopsis | Delta读取、合并、编码及安装 | RG/table收尾 |

直接SQL路径8次诊断中位，单位ms；各阶段中位不相加代替一次调用总和：

| case | batch校验 | batch解析 | group synopsis | group Delta |
| --- | ---: | ---: | ---: | ---: |
| 全列128行改变 | 0.177 | 2.717 | 0.207 | 5.482 |
| 全列1行改变 | 0.009 | 0.030 | 0.183 | 4.532 |
| 单列128行改变 | 0.053 | 0.274 | 0.018 | 2.522 |
| 全列128行同值 | 0.157 | 0.281 | 0.209 | 5.075 |

单列128行的PREPARE诊断同族分段为0.053/0.285/0.018/2.608ms。单列旧累计记录398行/2262435B，输入128行，输出526行/3059529B；直接SQL完整解码0.383、旧值散写0.529、新值散写0.220、编码0.453ms。group Delta包含前后查询/安装/对象释放及日志，不用2.522减七段中位猜某函数成本。全列128行改变的解析比其他case高，现有证据不足归因为CPU、IO或锁；保留反向/差异，不当通用目标解析瓶颈。

下一P1-1优先评估累计Delta的完整解码与散写之间重复字符串载荷复制：复用原codec、Native向量与现有pin/私有记录owner，先证明所有旧值完整验证、源生命期、异常路径及原资源上界，再做实现。需同时覆盖改变/新位置/同值及正常读写控制；不恢复已撤下的提前同值证明或全覆盖Move原型，不由计数下降直接报CPU收益。synopsis/input校验在本单列场景仅几十微秒，不先围绕它们施工。P0原600秒未归因、更广容量和其他P1/P2队列保持；core C++仍OFF，Linux未运行。

## 共享集成

独立提交f314b4192a7，推送遇远端73ec73e3ecc前进；审查后正常合并28fde3ccd27。CBO等成本深层计划比较保留未遍历pair/visited及累计100000上限，依赖环检查只续同起终点，新边或完成即清除进度；初始/最终强制比较保持。公共调度头真实六目标13步80.967秒重建；dml_stage_resume_merge_green_01六项6秒/0skip/冻结通过，覆盖PK冻结、source/谓词工作量、staged、同值Delta和nullable IN SQL文件；dml_stage_resume_merge_cli_01二十四项实际RBO/CBO SQL结果及冻结通过。core C++仍OFF，不把远端深链单元测试数记为本机结果；Linux未运行。

源/六模块/cache及调度头/源单列integrated_image，原诊断仍绑定diagnostic_image，不用集成后身份重贴原计时，不重跑原宽表诊断或P0长窗。P0/P1/P2剩余队列保持。
## 单列宽字符串更新复核

Windows Release f882f2f1a71 对应 update_ordinals_01 冻结镜像。复用 wide_delta_stage_compare_smoke 和 DUCKDB_ROCKS_TUNING_STAGE_TRACE=1。F:/db_test_data/storage_tuning_20261213 下 runs/column_stage_trace_01 一项通过，零跳过，镜像未变。evidence/column_stage_20261217a/analyze.py 复用上轮解析，80 批、80 组、1100 列合并事件和 320 个阶段记录通过校验。operators.py 复核 update_ordinals_a1、b1 及新诊断画像。

column_128 为 id 范围 [1408,1536) 更新 v0 长字符串。以下是 update_ordinals_b1 两份预编译首轮算子画像，每条只采一次，不与后续八次非画像中位直接相减。

|路径|扫描 ms|投影 ms|UPDATE ms|输入与输出|
|---|---:|---:|---:|---|
|Rocks|1.4425|0.3553|2.7994|8 页 8192 候选，过滤后 128 行|
|原生|0.0648|0.5370|0.1248|Index Scan 扫描并输出 128 行|

原生节点名为 SEQ_SCAN，按 extra_info.Type 和 rows_scanned 判断实际路径。Rocks 以扩展计数为准，通用 rows_scanned 为零，不能据此判定没有扫描。目标编码 128 次合计 13.2 μs。独立 DEBUG 诊断中，预编译八次中位批校验阶段 0.041 ms、目标解析阶段 0.276 ms、统计置脏 0.018 ms、Delta 处理 2.405 ms。旧值 398 行 2262435 B，新输入 128 行，完整输出 526 行 3059529 B。解码含旧值散写 0.590 ms，新值散写 0.208 ms，编码 0.884 ms。各段中位独立，不能相加推算总成本。该例不能外推为窄固定列或无主键表表现。

下一步沿 rocks_scan.cpp 的过滤绑定与游标计划核对范围条件在哪一步失去剪枝机会，保留完整原生过滤、目标定位和可见性。长字符串累计编码另行保留。未改生产代码或启用新的过滤策略。
