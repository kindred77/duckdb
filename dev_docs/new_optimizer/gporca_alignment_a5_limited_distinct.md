# A5：LIMITED_DISTINCT 的上下文与原生物理候选

状态：本切片已验证；Task 8、完整 A5/A6 继续开放。基线 `77f20cf3674`。

## 合同

常量 LIMIT 的 limit+offset（含溢出检查）不超过 100000 时，向直接孩子请求允许提前停止的分组结果；权限最多穿过一个输出 Projection，不穿过 Filter/Order/其他节点。请求进入 OptimizationContext 身份；完整结果可以服务该请求，部分结果不能服务完整或更大的请求。Projection 传递实际部分结果标记，Limit 消费标记。

LIMITED_DISTINCT 为独立的聚合物理实现。真实 child Job 搜索完整输入，固定 CostContext 子选择；current/baseline 原子细化，最终原生图按冻结配方构造。没有在 LIMIT 构造后替换已定价孩子的算法。提取时检查实际祖先 LIMIT/Projection 权限；放大或移除消费者后拒绝旧部分结果配方。

共享 `NativeLimitedDistinctPlan` 负责阈值、常量/offset、纯分组及 PerfectHash 稠密范围合法性，默认原生路径与 CBO 共用。GROUP BY 有聚合函数、ORDER 屏障及多 grouping sets 不获该实现。

## 统计与成本

运行时原生 LimitedDistinct 在处理完整 input chunk 后检查本地 hash table 的组数，输出可超出 N；多个 local table 还会合并。因此不把输出语义上界改为 N，也不把当前线程估计当成长期硬上界。估计包含每 worker 最多 N+STANDARD_VECTOR_SIZE-1 个组；current/baseline 保留原有效最大基数。

成本输入保留真实完整孩子的关系和成本，另记该算子自身预计消耗的行数；依据原生 GroupedAggregateHashTable 的容量、tuple block 和分组向量估计 global/local 状态。该算子不能 spill；变长状态保留 deferred/unknown 标记。停止位置和成本仍是估计，后续 A6 要求真实测量、分布偏斜和留出校准。

计算列统计复用原生 ExpressionFilter 服务：缺少基列统计时提供局部 typed unknown，保存返回的计算列 bounds，再冻结到选定计划统计。该服务包含原生常量和单调范围传播，不能称为完全不求值；原有 volatile 保护保留。原生完整与独立聚合准备共用分组键传播，包含 grouping-set NULL 与 additive statistics 规则，避免另外实现模运算或 cast 公式。

## 验证记录

[最终结果与逐批原始日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_limited_distinct_v1/result.json)绑定 1081 个源码/测试文件、10 个运行文件和 28 个参考文件；整个最终验证期间指纹稳定，原有 43 个工作区文件保留。

| 检查 | 实际结果 |
| --- | --- |
| 四项 C++ 定向合同 | 4 通过、0 跳过；包含剪枝开关、零/正搜索额度、真实子输入定价及过期消费者拒绝 |
| 固定物理执行 | 9 类形态 × 两额度 × 1/2 线程，共 36 图，各重复两次完整类型/元组汇总验证；另有默认原生阳性与正常 CBO 执行 |
| 新公共 SQL | 8 条查询；默认及 disabled/warnings/serializer 三配置各 1 文件通过 |
| 原 `distinct_limit.test` | 未修改任何断言；CBO 与默认原生各整份通过，包含原来未执行到的后半段 |
| 完整 CBO | 689/689、0 跳过、199 秒 |
| 相邻默认原生 SQL | 445 文件中 437 通过、8 条件跳过，另有 1 项部分跳过；95 秒 |
| 原冗余排序门 | 1 通过 |
| 原 AVG / DISTINCT 门 | AVG 盈利性仍失败；DISTINCT 为 21 通过、2 个原有计划失败，原断言保留 |

八个条件跳过分别为 autocomplete 2、longdouble 2、quack 1、sqlite_scanner 1、tpch 2；部分跳过为 mode skip instable。不能把这些范围记为已验证。中间阶段使用各自的身份/范围，不把最后的全范围指纹追溯归给早期 RED。

原始六类固定图 RED 证明缺少候选；后续原生范围 RED 与密集分组 RED 分别定位 Projection 丢失 metadata、独立聚合准备遗漏 group keys。错误的内存 operation whitelist 中间失败保留为诊断，不冒称语义 RED。密集范围资格必须消费选定子统计；初始候选若在最终准备时被拒绝，seed 继续尝试正常 Hash/Perfect 备选，因此零额度也保留可执行方案。新公共 SQL 的空输入 RED 修复了把计划最小整数 hint 写入原始估计行数的问题，统计行数与计划 hint 保持分离。

实际内存与成本校准尚未完成。静态审阅发现固定 STRUCT 的分组向量子分配没有在当前分量估计中单列；hash table 预估可能仍有余量，因此尚不宣称实际总内存低估或 OOM。A6 必须补原生 DataChunk/运行峰值测量，并据真实证据修正该资源描述。

完整聚合函数/类型/策略、其余消费者与 VOLATILE 上下文、其余族/规则/入口、完整生命周期和 A6 仍按既有矩阵推进。原 AVG/DISTINCT 其他计划失败项继续逐项保留；本切片不关闭 Task 8 或 A6。

## 远程集成

功能提交后远程前进两条存储提交，已正常合并。见[集成证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_limited_distinct_v1/integration.json)：21 个远程路径与冻结的 1081 文件及原有 43 文件均无交集；两个公共调度头只新增 `DUCKDB_API`，实际 Linux 编译器确认该宏为空，去除空宏后的头文件 token 一致，且当前六目标命令图没有宏覆盖或 Rocks 目标。Rocks 后端关闭；不宣称执行了 Rocks 或 Windows 验证。

合并后的 1081 源码/测试、10 运行、28 参考身份与已验证版本逐项相等，22 个功能源码/测试提交 blob 也与测试 SHA 相等。基于明确的 Linux token 等价与构建闭包证据复用本切片验证，没有机械重建或改写历史测试纪元。

## 阈值处的分组键投影定价

原文件 `distinct_limit.test:113` 在额外 CBO 配置下暴露了同一投影的两套价格。
`SELECT DISTINCT i FROM range(100000) t(i) LIMIT 100000` 必须读完输入。
修复前，剪枝开关与单、双线程的四种组合中，LIMITED_DISTINCT 为直接取列和哈希各计
100000，候选总成本 500390.625，高于普通哈希的 400439.625。差额恰好是 100000 行减去 49 批。

`NativePhysicalPlanBuilder::BuildSelectedAggregate` 为两条路径提取相同的分组键投影。
现在两者共用 `AggregateProjectionWork`。普通聚合传入本地输入行数，LIMITED_DISTINCT
传入预计实际消费行数。直接列引用按批收费，计算表达式保留逐行工作和适用的字符串扫描成本。
每个键的哈希仍逐行收费。这里没有提前停止收益，也没有改动候选顺序、平价决策或 SQL 断言。

`[cbo_limited_key_work]` 检查四种组合下可执行的受限候选，要求消费 100000 行，
额外 CPU 工作为 `100000 + ceil(100000 / STANDARD_VECTOR_SIZE)`。该检查覆盖直接键的成本归属，
多键、字符串和不同数据分布的实际耗时校准仍属 A5/A6 待办。

在[原额外 CBO 配置](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_ungrouped_distinct_work_v1/original_cbo_config.json)下，
`test/sql/aggregate/distinct` 的 23 份普通 `.test` 从本轮修复前 22 通过、1 失败变为
23 通过、0 跳过。早期 fanout 和 ungrouped FILTER 两份文件本轮修复前已经通过。
独立的 `test/optimizer/avg_rewrite_profitability.test:38` 在修复前仍有计划差异，
不计入这 23 份，见[AVG 成本审计](gporca_alignment_a5_avg_sum_cost_audit.md)。

## 按选中输入批量计算聚合工作

`PhysicalLimitedDistinct::Sink` 处理完当前块后检查分组数。普通聚合和受限 DISTINCT
现在共用 `SelectedInputRelation`，从选中的孩子取得统计、未知状态及预计交付批量。
`AggregateProjectionWork` 按该批量计算直接列引用。普通哈希的空分组集按输入批次计价，
DISTINCT 回放使用去重后的输入，分区聚合按收到的批次计算键工作。
受限路径按每个驱动的完整输入批次取整后再截到输入总行数。估算批量不能证明最大批量，
局部表容量和基数上界仍保留一个标准向量以内的超额空间。

`[cbo_limited_key_work]` 同时检查普通哈希和受限候选。512 × 67 交叉连接的直接键
全读需要 34304 次哈希和 67 次投影，原模型只计 17 次投影。
LIMIT 1 单、双线程消费估计从 2048、4096 行变为 512、1024 行。
保留原 100000 行对照，三组输入均覆盖单、双线程及剪枝开关。

单线程启用 debug_enable_cbo，预算 300000。对 range(512) 的列 i 做 SELECT DISTINCT i，
与 range(67) 交叉连接后交换左右输入，四次均选用 LIMITED_DISTINCT。
JSON 剖析中交叉连接及两层投影的 intermediate_rows 在 LIMIT 1 时均为 512，
在 LIMIT 34304 时均为 34304，与消费估计一致。分别返回 1 和 512 个互异且在范围内的值。

Linux reldebug 定向及相邻测试 31 项通过，零跳过。未跑全量回归。
多线程实际停止点、偏斜分布和实际峰值仍按 Task 10 验收。

### 切片输入的聚合批数

2026-12-19，P1 第 5 项。复用[首批偏移与缓冲前缀](gporca_alignment_a6_cte_admission.md#首批偏移与缓冲前缀)中的选定输入布局。
直接键投影、空分组集常量键、分区键及向量投影使用完整输入批数。LIMITED_DISTINCT
沿用原有占用率估算，需要的行数按所在流水线的实际批次边界取整，再分别计算按行哈希和
按批投影的工作量。没有已知串行布局时保留每个驱动的批量估算，不改变内存上界。

`[cbo_limited_key_work]` 在单线程和两种剪枝模式下对照普通与受限候选。
从 110000 行输入跳过 17 行，保留 98304 行。完整输入含 49 批，直接用总行数除以
2048 会漏掉最后一批。外层 LIMIT 1 预计消费 2031 行和 1 批。

单线程开启 debug_enable_cbo，预算 300000，执行 SELECT DISTINCT i，外层 LIMIT 分别为
1 和 100000。另用 19 行和 109981 行两个连续 range 经 UNION ALL 后跳过 36 行，
同样保留 98304 行。四次均选择 LIMITED_DISTINCT。JSON 剖析中受限算子、直接键投影和
内层 STREAMING_LIMIT 的 intermediate_rows 分别为 2031、98304。返回值均在范围内且无重复。
实际剖析核对的是行数，批数由切片边界推算。偏斜及并发停止位置仍按 Task 10 验收。

## 同基数输入的停止位置

[24 次剖析](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_limited_distinct_stop.csv)使用 reldebug CLI
（SHA256 `2e25d8bc789147be887e3afe006b74626dc132a0d6520a154d6d098b898f91cd`），
每次独立进程，256MB，线程上限 1 或 2，debug_enable_cbo=true，预算 300000，每组两次。
对 range(1048576) r(i) 投影 x，取 DISTINCT x 或 struct_pack(a:=x,b:=struct_pack(c:=x))，
LIMIT 32。每次均选 LIMITED_DISTINCT，返回 32 个不同的合法值，嵌套字段一致。

| x | 扫描和去重输入行数 |
| --- | ---: |
| i%1024 | 2048 |
| i//1024 | 32768 |
| CASE WHEN i<983040 THEN 0 ELSE i%1024 END | 985088 |

前两组频数完全相同，停止位置相差 16 倍。仅凭行数和 NDV 无法区分，保留均匀估计，
不从这组样本拟合系数。JSON 系统缓冲峰值均为 332320 B，累计分配指标 524288 B，无溢写。
线程上限不能证明并行消费，缓冲峰值也不覆盖全部向量分配。PrepareLimitedDistinctCost
只计顶层物理宽度与一份有效位，而 VectorCache 递归分配 STRUCT 子向量。
该缺口独立于停止位置，修复后随产品门复核实际并发与峰值。

## 固定分组向量容量

按 PhysicalLimitedDistinct 的 sink 和 source 核对。全局和各本地哈希表仍分别按容量和行块估算，
分组块按每个本地 sink 一份、全局 source 一份预留。相加是保守容量，不能推断各阶段同时达到峰值。
复用 NativeTypeWidthWalk 的可恢复栈，每个向量计有效位容量，STRUCT 累加子向量，
ARRAY 按元素数放大子向量容量，叶子按物理宽度计。统计行宽继续走原口径。
可变长布局继续延后内存检查，未据此推断堆占用。

单线程 LIMIT 10 比较 struct_pack(a:=i) 和 struct_pack(a:=i,b:=struct_pack(c:=i))。
两种布局各表均只需一个行块。旧定价均为 590336 B，未体现新增子树。
标准容量 2048 时每块增加 16384 B 数据和两份 256 B 有效位，两块合计增加 33792 B。
[cbo_limited_resume] 修复前开启和关闭剪枝均失败，修复后分阶段与连续定价均通过。
同批受限去重键、规则、投影、合同、属性和哈希状态恢复共 7 项通过，零跳过。

### 并发消费和原生峰值

173c4b4ab61 工作区，复用上一轮 libduckdb.so，SHA256
`fcf9b1fb0a7ca81c726bdfd87e1c00919da6803f208fbe30fb5d7d68173e907c`。
Ninja 预检无待编译对象。复用上文聚集输入、标量与双层 STRUCT、256 MB、预算 300000。
range 改为先在单线程内存库中建实体表，避免单个 range 源限制并行度。复用 SQL 结果校验、
OperatorMetrics 和 DBConfig 分配器接口补足原剖析没有的线程见证与分配回收记录。

```sql
CREATE TABLE src AS SELECT i//1024 AS k FROM range(1048576) t(i);
SELECT DISTINCT x FROM (SELECT k AS x FROM src) q LIMIT 32;
SELECT DISTINCT struct_pack(a:=x,b:=struct_pack(c:=x)) FROM (SELECT k AS x FROM src) q LIMIT 32;
```

每个线程数、布局、探针开关和块池开关组合独立进程，连接内重复三次。
探针将 k 换成 watch_key(k)，按实际线程累计行数并引用输入向量。第二块进入时等待全部
预期线程到达，超时三秒即失败。由此证明多个线程已消费首块，不要求同时进入合并锁。
无探针对照不推断线程数。两次单任务构建与测量采样最高 58°C 和 56°C。
[48 次记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_limited_distinct_workers.csv)均为 LIMITED_DISTINCT，
每次取回 32 个不同的合法键，嵌套字段一致。12 次双线程探针均有两个实际线程，
11 次各读 32768 行，一次为 32768 和 28672。逐次合计等于去重输入。双线程所有试次
合并输出 52–64 行，外层 LIMIT 截断。原单线程 32768 行停止位置保持。

| 线程 | 键 | 默认块池下剖析缓冲峰值增量 B | 默认块池下分配峰值增量 B | 关闭块池后分配峰值增量 B |
| --- | --- | ---: | ---: | ---: |
| 1 | BIGINT | 332320 | 119328 | 643616 |
| 1 | STRUCT | 332320 | 135712 | 660000 |
| 2 | BIGINT | 627232 | 172576 | 959008 |
| 2 | STRUCT | 627232 | 188960–221728 | 975392 |

DBConfig.allocator 委托默认分配器，按分配、释放和成功重分配的请求字节差原子累计，
记录查询前到返回结果时的最大净增量。块池默认可绕开该计数，关闭仅作诊断。
缓冲池基线 9965552 B，剖析按算子采样，峰值可能遗漏瞬态。两列口径重叠，不相加。
48 次均无溢写，关闭剖析并释放结果后，两项占用均恢复到各自查询前读数。

关闭本项并发与峰值观察。分配计数涵盖查询其他阶段，也不覆盖全部进程分配。
不能把它作为算子独占峰值或 RSS。保留现有容量估算，不能由排列未知的输入推断准确停止行数，
也不从此处推广到变长键、跨主机或其他并行度。
