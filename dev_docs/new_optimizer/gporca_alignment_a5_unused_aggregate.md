# A5：未使用聚合状态候选

> 本文保留该切片纪元的状态数下降规则与证据；当前有效进展判定已扩展为聚合状态加投影槽总数下降，见[投影清理后续切片](gporca_alignment_a5_aggregate_projection_slots.md)。

本切片补 Task 8 的未使用聚合状态清理，不关闭完整 Aggregate/UNUSED_COLUMNS 规则迁移或 A5/A6。

## 真实缺口与实现

原生 LIST 函数改写把有序 LIST 转为无序 LIST 加标量 list_sort，同时留下 COUNT helper。公共聚合消除会共享重复 LIST/COUNT，但不会删除无引用的 helper。独立原生 RemoveUnusedColumns 阳性对照能移除 helper，保留两个有序 LIST 的完整值、类型和输出槽；修改前实际 CBO SearchEngine 未产生对应可定价固定选择，形成运行 RED。

`native_unused_aggregate` 在 public Projection → Projection* → Aggregate → opaque 输入的有界片段上调用原生 RemoveUnusedColumns。独立消费冻结 UNUSED_COLUMNS 策略，公共聚合及函数改写的策略保持各自控制。原生列引用收集、绑定替换、分组和无分组退化语义全部复用，没有第二套列裁剪实现。不透明输入只保留布局/原组身份，不重写源或把 EMPTY carrier 视为空表。与公共聚合规则共用原有逐匹配节点的副作用/发生身份保护，没有放宽 Memo 校验。

仅当聚合状态总数确实下降时发布完整候选；全部状态仍被引用时不增加候选。原生 RemoveUnusedColumns 增加默认空 checkpoint，并在实际 operator、expression 和裁剪列表入口检查；嵌套 pruner 使用根实例同一回调。局部停止保留原始 Memo，重试不清零查询预算。

## 验证范围

真实 current/baseline、有限成本和最小估计成本验证后，按固定配方构造 native Ungrouped 聚合，实际向量只有一个 LIST、没有 COUNT；同图执行两次，两个升降序结果及完整 LIST 类型一致。额外 volatile 输入测试同一固定图得到 1..5、6..10 的两种排序，currval 最终恰为 10，证明没有规划期或重复求值。

十种独立/冻结/全局禁用/零额度配置，32/128/512 三个局部额度停止与同预算恢复，64 列的完整结果检查，原生第 100 个 checkpoint 中断与新副本恢复均通过。默认空回调没有泄漏前一实例的 checkpoint。七种类型/布局语义配置包含重复别名、空输入、相同/不同 FILTER、仍需保留的 COUNTstar、VARCHAR LIST 和零聚合状态的分组输出；这些额外配置以禁用优化后的固定逻辑选择核对完整结果/类型，不冒充上面的固定物理图证据。

实际日志及来源身份见[验收结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_unused_aggregate_v1/result.json)。共享原生接口改动后 13 个目标重建通过；测试补充后两个目标重建通过。单项 1/1，定向/相邻 **52/52、0 跳过、19 秒**；原生列裁剪 24/24、4 秒；完整 CBO **663/663、0 跳过、172 秒**。原生聚合范围 206 通过、3 条件跳过（两个 longdouble、一个 TPCH）、55 秒；公共 SQL 3/3，禁用优化器、warnings-as-errors、序列化配置各 3/3；原冗余排序配置门完整 1/1。

802 份源码/测试、8 个运行文件、26 份参考文件在各阶段前后一致，原有 43 份工作文件保留检查通过。AVG 盈利性原第 38 行仍失败；DISTINCT 21 通过/2 个计划断言失败，失败后的语句仍不算已验证。

## 继续保留的范围

本规则仅发布聚合状态数下降的片段；状态数不下降的操作数/投影清理、其他关系/消费者上下文、完整类型/函数/策略、内在 VOLATILE 聚合及全部 UNUSED_COLUMNS 规则仍须审计。不以本例证明单个内部 helper 的全部工作均有硬额度。其他族/入口与旧接口退出、A6 全产品与资源生命周期、真实固定候选成本/资源/留出测量及最后整分支审计保持原范围。AVG 盈利性和 DISTINCT 原计划门按实际失败继续开放，不强选算法或改弱断言。

## 远程集成

首次 push 时远程增加 Rocks pending base flush 等提交，已正常合并。[集成核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_unused_aggregate_v1/integration.json)记录 12 个 Rocks/测试/存储文档路径；后端禁用且不在 Ninja 活跃闭包。合并前后 802/8/26 身份及原有工作保留检查完全一致，沿用本纪元结果，没有机械重建或声称运行独立后端测试。
