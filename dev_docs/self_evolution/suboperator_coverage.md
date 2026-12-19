# Suboperator 业务覆盖

2026-12-19，DuckDB 94aae14fa1d 加本次盘点，Linux Release LLVM 19。yihudb f5c4417f 的 queries_full 实有 778 份 SQL。逐份用原生 planner 构建物理计划，共 5840 个节点、471 个归一化结构签名。历史 [804 份盘点](m53f.md) 的分母、采样耗时和计划身份不搬到本次。

## 当前基线

按查询去重，有一个完整算子满足对应条件即计入。[按算子输出组合的明细](suboperator_coverage.csv)中 roots 保留同层多输出及重复根，pass 是纯透传。outside_bound 为该组尚无任何可绑定算子的查询数，不同组不可相加。不包含扫描内部下推、聚合等未接入当前绑定的路径。

| 层次 | 证据 |
|---|---|
| L1 语义表达 | 可证明下界 16 条。签名隐去常量和实际实现，不能仅凭名称断言语义等价 |
| L2 完整绑定 | 16/778，2.06%。Filter 为 11/101 个算子、11/100 条带独立过滤的查询。Projection 为 5/2763 个算子、5/623 条带投影的查询 |
| L3 实际编译 | 上述 16 个逐一通过受限编译和图身份检查，释放后预留字节归零 |
| L4 实际执行 | 此次没有执行原始 SQL，不能从计划推算布局命中率 |
| L5 净收益 | 沿用[独立留出评审](m53l.md)，本次未测当期流量和收益 |

Filter 命中 Q222、Q267–Q269、Q274、Q292–Q296、Q301。Projection 命中 Q77、Q78、Q545、Q547、Q552。实际发布还受验证、工作量和资源门限制。

## 能力与下一步

| 现有能力 | 已贯通的路径 | 缺口 |
|---|---|---|
| LoadColumn、LoadConstant、Compare、Conjunction、EmitSelection | INTEGER 合取、受检转换比较 | BIGINT 单列通用比较与递归布尔组合 |
| IsNull、IsNotNull、SetContains | 判空已有图语义，集合已接 SMALLINT、BIGINT | 判空嵌套及与比较组合 |
| CheckedInt32Cast、BigIntToDouble | 受检过滤、浮点乘法输入 | 多输出、其他类型与异常顺序 |
| MultiplyDouble、DateTruncMonth、EmitValues | 乘法、按月截断与透传列 | 同层多计算、日期差、星期提取、CASE |

优先用已有原语组合。未绑定 Filter 中，单列 BIGINT 的四种有序比较及等值比较、判空、AND/OR 树共 39 条结构机会（15 条比较、10 条判空、14 条组合）。仅统计整棵树只含同一个 BIGINT 引用、BIGINT 常量和上述布尔节点者。尚需核对回调、常量合法性与执行合同。预计结构上限新增 39 条，不能当作实测增益。

其次用热点证据筛选投影。506 条有非直接引用的投影，BIGINT 到 INTEGER 根转换涉及 297 条，可能含宿主内部转换或与其他输出共存。DATE 相减根涉及 18 条，dayofweek 根涉及 2 条，后者有历史 Q554 高工作量证据。单个根出现次数不能直接算新增覆盖。扫描下推涉及 437 条，聚合更新涉及 427 条，保留宿主边界。暂不按表达式数量扩张类型或移动谓词。

## 复核

复用 workload_inventory.cpp 的原生规划与 summarize_inventory.py。YIHUDB_COVERAGE_ROOT 指向业务根目录，YIHUDB_INVENTORY_PLAN_IDS 指定逗号分隔的 SQL 文件主名，和执行样本的 YIHUDB_INVENTORY_IDS 互斥。运行 Self evolution YihuDB inventory。受限 LLVM 构建逐项编译，其他构建仅报 bound。按完整目录核对日志可用以下命令。

```bash
python3 test/selfevol/summarize_inventory.py --coverage build/p0_plan.log ../yihudb/test/queries_full build/p0.csv
```

先检查 Q75、Q78、Q222、Q267、Q545、Q611 的绑定与拒绝，再遍历完整清单一次。缺失、重复、未知状态和未完成日志均被拒绝。前后核对 778 份输入和源码、CLI、编译子进程、专项测试包、test 扩展 SHA-256 一致，后五项前缀为 42a00f946adc2c28、8ef63aea5a30a884、8bec2463c70431b6、bcf4583345b3bd1f、8a843b48c109e070。

## 单列 BIGINT 组合复核

0744ec628b6 加本片。原始实现未能构建判空与区间的 OR。新路径先尝试原有集合、转换和合取，失败后递归降低同槽 BIGINT 与非 NULL 同型常量的内建比较、判空、AND/OR。仍使用原有 SEIR 节点和有界 filter-v2 请求，最多 32 个布尔项，常量留在本次宿主绑定。只有 TRUE 被选中，因此 AND/OR 可组合各子式的 TRUE 集合。NULL 分支不读载荷。此性质不能直接推广到 NOT 或输出布尔值。直编路径支持 Flat 和 Dictionary，未开放目录发布。

按首次清单中的 BIGINT 残留过滤、全部既有命中 Filter 与 Q305 对照复查 77 份计划。按查询、路径、算子核对编译回执，原有 Filter 11 条保留，另 39 条全部通过构图和受限编译。结合未变的投影基线，L2/L3 至少 55/778（7.07%），其中 Filter 50/100，Projection 5/623。仅为定向增量核对，未重复全量规划。新增构图清单如下。

- 组合 14 条，Q07、Q320–327、Q329、Q366–368、Q550。
- 判空 10 条，Q302、Q304、Q534、Q582、Q584、Q585、Q631、Q710、Q722、Q723。
- 比较 15 条，Q460、Q468、Q469、Q482、Q486、Q491、Q531、Q543、Q544、Q548、Q630、Q632、Q633、Q679、Q721。

17 项定向回归通过。新测试对照原生选择向量逐行验证两种入口、INT64 极值、NULL、重复字典索引、常量重绑、混列拒绝和最后释放。CLI、worker、专项包和 test 扩展 SHA-256 前缀 1900e728218abd6d、1ef780a278ba5740、944949a12f0cbdbb、fcc88b66cb87bbcb，复核前后一致。

## 原始业务命中与常量向量

9eab1869d24 加本片，运行 Self evolution YihuDB bigint predicate。按[实施计划](implementation_plan.md)在 4 线程、4 GB、原生 planner 下固定一次受限编译。编译绑定用 -3 和 5，原查询绑定使用 10000000 和 10001000。Q320 先原生，Q329 先专用。两条 SQL 使用不同聚合，逐对完整结果一致。只验 L4，固定探针无目录发布，不作性能结论。

| 查询 | 残留过滤输入行 | 输出行 | 旧适配行 | 旧回退批数 | 新适配行 | 新回退批数 |
|---|---:|---:|---:|---:|---:|---:|
| Q320 | 128490936 | 29989605 | 98502324 | 14644 | 128490936 | 0 |
| Q329 | 128490936 | 29989605 | 98502324 | 14646 | 128490936 | 0 |

首次均有 29988612 行回退。外连接整批未匹配可产生常量 NULL。新增常量差分在旧入口失败。仅为单列 BIGINT 组合增加 Constant 适配，先验证物理类型和逻辑长度，按一行求值，选中时有序展开全部逻辑行，仍要求足够的输出空间。相同业务输入复核均无回退。差分覆盖 NULL、命中与未命中常量、重新绑定、过短输出和相邻路径。另跑 10 项定向回归通过。

测量前后源码、二进制、两份 Parquet 和 SQL 的 SHA-256 均一致。CLI、worker、专项包、test 扩展前缀分别为 123c08ff18b6b61b、1ef780a278ba5740、866698c77c0fd532、5dd9353106d2f690。cust、orders、Q320、Q329 为 7ee5f5e6d5dd131c、9492a444f981096c、aac7f1766d63fdde、ed0d251a1522475a。
