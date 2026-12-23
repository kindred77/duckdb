# RG元数据读取复用验收

2026-12-15。状态：P1执行中，整体专项仍active；主入口见[主跟踪文档](主跟踪文档.md)。

## 原因与复用边界

检索SnapshotCore::Bases/RowGroup/ReleaseRowGroupCache/TakeMetadata、原范围副本门与私有/预算/快照测试、NativeReadCounts和RocksDB PerfContext。现Bases已在同快照row_groups/bases缓存完整元数据，metadata_gate下成对装入、失败和淘汰一起移除，但每次仍先Get RowGroupKey并复制编码值，再检查缓存。已有范围副本切片画像显示17RG单列manifest fetch约9ms，持续小批读取也重复调用；不是仅凭墙钟猜锁/IO。

复用原row_groups缓存及同一metadata_gate，只有未缓存时执行原存在性Get与RowGroup完整校验；已验证的不可变快照缓存无需再次读取同一记录。保持冷态/私有新表缺失→空manifest、缓存淘汰重读、原table/tablet/RG身份和布局校验、owned manifest副本、全scope/private覆盖检查、原预算/文件pin/旧快照及认证；不增缓存、不改格式/模型、事务保护或资源权威。删除被替代的warm重复Get，不能将所有Get全局关闭。

## 验证范围

扩展原rocks_manifest_read_range门，沿用现有原生PerfContext计数及异常安全恢复开关；warm Bases读取编码字节应为0，原实现先取得真实RED，cold淘汰后必须重新读且值/目录正确。不存在的RG仍沿原缺失合同，无新计数器/热路径计时开销。原范围/NULL/私有wide来源/owned副本/淘汰/身份反例保持。

六目标重建核实内部公共头依赖；定向范围、原目录/私有/旧快照/预算、SQL DML/多tablet与GC相关相邻门，原生供数类型/值保持。沿用F盘run_current_baseline.py八查询五状态（545记录/80计划）同合同A/B，必要时在具体异常或噪声边界补平衡重放，保留所有对照与非时间工作量，不预设SQL倍率。已有直接工作量证明可独立验收；若出现可归因超噪声回退不得用Get减少掩盖。

影响面为Bases的重复元数据取值，读/写/维护共同调用，故保留五状态代表而不是只测SUM；不授权全领域/full套件或重复423秒P0长跑。所有数据F盘、独占build/数据、原8GiB采样停止线，源码/六模块/cache/driver冻结并归档；先A旧实现，再B，测试过程不并行修改。T4未决/T6延期不变，P0长稳/容量及P2继续。


## 当前证据与噪声复核（执行中）

rg_manifest_get_red_01仅预期断言失败：已缓存Bases仍返回680字节原生Get值；是逻辑取值/复制字节，不是物理盘IO。补丁仅将原存在性Get放入缓存未命中分支。green_build_01六目标实际37步通过（内部头真实依赖），green_01为25项/52秒、0skip/冻结通过；warm值字节0、冷态重载>0，原NULL/范围/私有/owned与淘汰/身份反例均通过。

首轮before_01/after_01各545记录/80计划、冻结与字段通过，45条rocks_work/supply_work非时间字段全部逐项相同。clean q0 fetch0.8264→0.1149ms、rewrite q0 2.7998→0.2221ms，其余父子阶段不相加。正常clean q0 73.577→70.892ms、rewrite q0 79.549→77.397ms只属本对照，不报倍率。B的clean q7 Rocks+11.155ms、Native+13.952ms；clean q6 Rocks+4.953、Native+5.266ms，sparse q7及dense q6也完整保留。因分组控制出现同向波动，需要在原源码/六模块精确B/B2、A/A2重放补平衡，不能据此提前接受或宣布回退。

A/B源、六模块/cache和两driver分别归档rg_manifest_get_before_20261215a、rg_manifest_get_after_20261215a。重放只恢复已冻结文件，不构建；最终恢复B并核对全部SHA，对应build中的对象仍为B，不用copy2旧mtime下的no-work冒充重新编译。P0正式423秒不重复，后续补双tablet单写者smoke覆盖默认SQL变更。


## 局部验收结果

四run按A1/B1/B2/A2完成，各545记录/80计划、0skip/冻结/字段通过；A/A2、B/B2全部输入哈希精确一致，45条非时间诊断记录跨四run完全一致，已恢复B的源码/六模块/cache并逐SHA核对。rg_manifest_get_mutation_smoke_01为双tablet默认单写者5秒通过，含变更/旧快照/重开；不代替之前423秒正式门。

| q0 manifest fetch阶段 | A1 / A2 ms | B1 / B2 ms |
| --- | --- | --- |
| clean | 0.8264 / 0.6247 | 0.1149 / 0.1181 |
| rewritten | 2.7998 / 2.7226 | 0.2221 / 0.4624 |

同一示例warm原生Get值字节680→0，冷态重载仍>0；仅此为原生逻辑返回字节，不冒充物理盘IO。所有owned副本/页/行/Delta/bitmap等非时间工作量一致，新增常驻结构/字段/配额为0。fetch含锁/取值/副本等墙钟，不能称exclusive CPU或将父子阶段相加。机制证据和阶段下降支持接受该局部切片，不能据此宣布关键路径对齐。

正常q0 rewritten：A1/A2 79.549/79.773ms，B1/B2 77.397/77.877ms；clean q0 A73.577/71.219、B70.892/71.887，clean非PK q2 A60.136/58.600、B59.562/59.968ms，说明不能统一报所有SQL固定倍数。clean q6：B2/A2 Rocks87.138/85.929、Native40.727/40.373ms，原始变慢保留；q7的B1抬升伴Native控制抬升，B2回到90.034（A2 90.525）ms；sparse q7 B1 94.104、B2 90.053，A90.136/90.585；dense q6从A1 92.556逐步至A2 99.427ms，B94.217/97.823且Native末段同向。未看到可独立于控制/时间漂移、归因到本补丁的稳定回退，不删除任何控制，也不以单个正常窗口推断优化倍数。

整run采样WS峰值A525.43–552.14MiB、B535.74–590.75MiB，区间重叠，B1高值及所有样本保留；含准备/oracle/两后端，不作单查询或产品内存上界。原Node/事务/metadata/native budgets均未改变，没有新缓存容量。完整40组SQL medians、work_control、summary及精确身份位于F盘after归档，仓库[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/RG%E5%85%83%E6%95%B0%E6%8D%AE%E8%AF%BB%E5%8F%96%E5%A4%8D%E7%94%A8%E6%A3%80%E6%9F%A5%E7%82%B9.json)保留小摘要。无需机械重复ABBA；后续源码机制/矛盾/发布覆盖再补对应范围。

剩余：P1逐页范围访问、Base认证/解码和持续DML的计划/工作量成本；P0长期稳定/有界容量、P2 PK/写入维护继续。原T4职责待确认及T6延期不变，不改变格式、原模型或提交保护。


推送前审查并正常合并4a8d7fc7514（含3f48765c2c5）：Window参数及frame公共槽登记下沉、执行器聚合策略保持原次序，CBO复用原生argument/filter/frame/partition求值位置计价；有公共Window头及运行时变动，无存储设计变化，E3产品共享选择仍未开启。需六目标真实重建，除原25项存储门外，定向补CSE及Window常量/naive/distinct/排序重绑/异常标量/filter/负range/退化frame/分区参数/流式/排序collation，不能只用原读小门代替；核心C++门关闭，不算远端固定候选测试为本机执行。正常五状态查询不含Window且CBO=false，四run精确重放证据保持原模块身份，不机械重跑ABBA。合并后另补双tablet变更smoke和narrow33核实当前供数。


合并后rg_manifest_get_window_merge_build_01六目标实际10步通过（Window/physical plan/CBO和各模块重链），window_merge_green_01为39项59秒/0skip/冻结通过；双tablet变更smoke5秒、narrow22秒/33记录/4源记录及字段/冻结通过。本切片内部头/测试与ABBA的B逐字一致，最新核心及六模块/cache/driver另归档rg_manifest_get_merged_20261215a；四轮正式成绩保持原冻结身份，核心C++候选门关闭，未重复ABBA或423秒P0门。整体P0/P1/P2继续active。
