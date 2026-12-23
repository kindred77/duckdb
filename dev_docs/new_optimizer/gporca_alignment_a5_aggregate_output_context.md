# A5：HAVING 消费者引用与未使用聚合状态

> 本文保留该切片纪元的状态数下降规则与证据；当前有效进展判定已扩展为聚合状态加投影槽总数下降，见[投影清理后续切片](gporca_alignment_a5_aggregate_projection_slots.md)。

本切片补 Task 8 的消费者引用传播，不关闭完整 Aggregate/UNUSED_COLUMNS、全族迁移或 A5/A6。

## 真实缺口与实现

对于上层只取分组键、内层计算 AVG 并以 HAVING COUNT(*) 过滤的查询，公共 CBO 原已能正确执行；独立原生 RemoveUnusedColumns 能删去无人引用的 AVG。修改前，九组实际产品规则的完整探索和真实 SearchEngine 定价产生 11 个可执行固定根，均仍含 AVG 与 COUNTstar；每个固定物理图重复执行结果正确，但没有 COUNTstar 单状态候选。这是候选覆盖 RED，不是公共 SQL 结果错误。

新增有界 AggregateOutput 模式，允许父 Projection 经 Projection/Filter 链匹配 Aggregate，聚合输入继续作为 opaque 原组边界。只有 native_unused_aggregate 使用此模式；旧公共聚合及排序模式保持原行为。沿用原生 RemoveUnusedColumns 收集 HAVING 及上层表达式引用，保留严格状态数下降、冻结 UNUSED_COLUMNS 策略、BINDING_LAYOUTS 依赖、发生身份/副作用检查及原子停止合同。没有复制原生列裁剪算法、改动统计服务或扩大源复制范围。

## 验证范围

修复后真实定价包含 COUNTstar 单状态逻辑及 Hash/PerfectHash 固定物理候选。按真实固定配方构造全部可执行根，每根实际执行两次，完整 INTEGER 键 1、2、输出类型及结果一致；基线保留与有限/最小估计成本检查通过。

模式检查证明旧 Projection-only 模式不穿过 HAVING，新模式匹配一层 Filter、一层 Aggregate 和一个 opaque 输入，不复制 GET；错误声明 BINDING_EXPRESSIONS 仍被原注册校验拒绝。真实 random() HAVING 触发独立求值保护，不发布候选或改变 Memo。128 个未使用 AVG 的 32/128/512 局部额度均原子停止，同一查询预算重试生成只含 COUNTstar 的完整候选。

另外四组完整九入口语义对照覆盖 nullable COUNT(v)=0、SUM(v)>20、上层 WHERE 与 HAVING 组合，以及保留 COUNT(*)+1 输出。各自先证明原生裁剪阳性，再检查真实定价中的裁剪逻辑选择和完整值/类型；这些四组采用禁用优化后的固定逻辑选择执行，不冒充上述固定物理图证据。

四组完整空间检查使用测试专用 1000 万预算，不清零共享预算、不禁用其他规则、不放宽 COMPLETED 断言。实际工作量依次为 654158、654158、2017528、13011；对应 groups/expressions 为 299/299、299/299、612/612、20/20。先前 30 万和 200 万诊断停止保留为预算证据，不能据此声称默认预算完成全部探索，也没有修改生产额度。实际默认公共 SQL 与配置另行验证。搜索资源与剪枝/成本校准仍归 A6。

实际来源及日志见[验收结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_output_context_v1/result.json)。生产改动后 22 个目标重建通过；定向/相邻 **57/57、0 跳过、13 秒**，完整 CBO **668/668、0 跳过、170 秒**；公共 SQL 3/3，禁用优化器、warnings-as-errors、序列化配置各 3/3，原冗余排序门 1/1。原 AVG 盈利性第 38 行、DISTINCT 两个计划断言仍失败（DISTINCT 21 通过/2 失败），后续语句不算已验证。原生列裁剪及聚合服务源码未变，沿用前一已发布切片的原生 24/206 范围证据，不机械重复无影响的默认测试。

802 份源码/测试、8 个运行文件和 26 份参考文件在各回归阶段前后一致，原有 43 份工作文件保留检查通过。格式检查通过。

## 继续保留的范围

状态数不下降的操作数/投影清理、其他消费者及输入上下文、完整函数/类型/策略、内在 VOLATILE 聚合、全部规则及族迁移仍开放。AVG 盈利性和 DISTINCT 原计划断言保持原样；实际固定候选成本/资源/留出校准、完整默认与产品门、最终整分支审计继续归 A6。废弃接口随替代切片退出，不能将局部绿色结果视为全族完成。

## 远程集成

首次 push 遇到远程存储提交前进，已正常合并，无冲突。[集成核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_output_context_v1/integration.json)记录 19 个 Rocks/测试/存储文档路径；后端与 programs 关闭且 Rocks 不在 Ninja 活跃闭包。合并前后 802/8/26 身份和原有 43 份文件保留检查完全一致，沿用本纪元验证；没有机械重建或声称运行独立后端测试。
