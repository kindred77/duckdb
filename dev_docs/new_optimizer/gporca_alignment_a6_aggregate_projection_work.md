# 聚合参数及 FILTER 的投影工作

固定的无分组聚合计划复现了一个估价偏差。三行输入上，`sum(k+1), max(k+1)` 在物理图中共享一列参数投影，`sum(k+1), max(k+2)` 有两列。原聚合 CostContext 却都计入 24 个额外工作单位。初次测试读取了外层恒等投影的零成本，正式反例改为读取实际聚合 CostContext。

原生聚合构造和 CBO 现在共用投影槽位的绑定规则。相同且可共享的表达式复用槽位。DISTINCT 参数维持独立布局，volatile 表达式不合并。分组 FILTER 按实际投影复用计价，无分组且保留在聚合内求值的 FILTER 只在投影列引用层应用本次逻辑。原生已有的 FILTER 选择向量共享属于下一层执行工作。

参考 GPORCA 的 `AggregateExtraCost`、`AggregateUpdateWork` 与 `CPhysicalAgg::FAggregateWork`，将标量投影求值与聚合状态操作区分。本次扣除已复用投影对应的那份标量工作。每个有效表达式仍沿用原节点单位及选定输入行数，状态更新、合并和终结的工作量仍待建模与校准。

固定图检查覆盖了无分组的参数共享与分组的 FILTER 共享，并在相同输入行数下核对投影列数和估价。32 项定向和相邻检查通过。默认原生 SQL 四份完整通过，含确定性 FILTER、volatile 序列、DISTINCT 参数以及有序聚合。分组夹具最终使用在当前数据中均非恒真的不同谓词来核对两份实际 FILTER 投影。

完整 CBO 的 796 项经独立核对后分成八批，795 通过、1 个原 Q16 预算失败、0 跳过，无热中止。九项 Q16 候选图与成本对照一致。共享判定增加可选生成工作 154、必需工作 16，当前为 492415 和 308534。原 300000 预算两种剪枝仍耗尽，DISTINCT 为 22 通过及第 431 行失败，AVG 保留第 38 行失败。失败后未执行的语句不计为覆盖。SAMPLE 和 TopKey 本轮通过，历史问题继续跟踪。[原始验证结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_aggregate_projection_work_v1/result.json)

验证前后 20547 项源码、10 个运行文件、16 份参考一致，原有 290 项内容保留。本项完成投影共享估价的修复，完整第 4 项和第 1–6 项继续开放。

实现提交 `567926c2626` 正常合入 `a7e575509f3` 的 24 项存储文档更新。合并后源码、运行文件及参考身份相同，六目标预检无需重建。[集成核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_aggregate_projection_work_remote_integration_v1/result.json)

## 列引用和定长常量按批计价

聚合前的原生投影给每个槽输出一个向量。CBO 用与普通投影相同的模型，按批次给整列引用及定长常量计价。分组键和 DISTINCT 参数保存原生构造的独立槽，普通参数与 FILTER 则沿用已有槽共享规则。投影中的计算表达式、内联 FILTER 的比较和字符串扫描仍按输入行计价，去重表和状态更新沿各自的行数计算。

定向对照使用 3 行和 4,097 行。基线对 4,097 行无分组共享 FILTER 记了 20,485 个额外单位，因为两个批次投影槽也被逐行计费。对照还保留了无分组计算参数、有分组 FILTER、独立 FILTER 和独立 DISTINCT 槽。

修正后，无分组共享 FILTER 为 12,297 个单位，三个逐行节点各处理 4,097 行，两个批次投影槽各处理三批。分组共享 FILTER 从 36,873 降至 32,779。37 项定向验证及另外 10 项分组状态、分数行数和完美哈希验证通过，均无跳过。

沿用 A5.6 的 48 条规划对照。24 条非聚合记录逐字段一致，聚合对照的候选数量一致。原始 CBO 配置下，AVG 第 38 行和 DISTINCT 第 431 行仍未满足各自的 EXPLAIN 断言，两项继续开放。失败后的语句未纳入覆盖。
