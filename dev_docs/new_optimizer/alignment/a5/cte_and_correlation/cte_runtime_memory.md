# A5.4：CTE 资源拒绝、模式切换与固定图恢复

更新：2026-12-10。状态：本切片已验证；Task 6 / A5.4 与 A5/A6 整体未完成。

## 验证合同

前一切片区分 CTE 的必需峰值和条件物化估计，允许未被必需资源证明不合法的自适应计划进入原生运行时。
这里补实际资源拒绝，避免把 `memory_check_deferred` 误解为所有模式都能在额度内执行。
本切片补原生资源拒绝测试，并修复同图由物化切换为流式时保留旧 working table 的清理缺陷；未改变成本或原生模式选择策略。

复用既有可控表函数，但不启用其中的故障注入；实际返回 200000 行 BIGINT/VARCHAR，含 NULL 和非空字符串。
三种模式各按零/正常可选工作预算构造固定 CBO 图，共六个图。
优化/绑定对象释放后再执行，collector 每次检查相同根，不能通过重规划或重建图绕过恢复问题。

| 阶段 | 原生配置 | 核对 |
| --- | --- | --- |
| 构造 | 查询线程 1，128MB，禁止临时落盘 | 真实 Memo/Engine/提取/原生构造；源尚未初始化 |
| 小额度执行 | 同一图改为 1MB，仍禁止落盘 | streaming 两图成功且 working table 为零；materialized/hybrid 四图真实 OOM，producer 已输出但未输出完，源状态释放 |
| 提高额度重用 | 同一图改回 128MB，仍禁止落盘 | 每图连续执行三次，完整结果类型/元组与独立 oracle 一致；实际模式、consumer 数量和物化人口正确 |
| 销毁 | 释放原生预备计划 | buffer 使用回到原有基线 |

每门新测试共 24 次执行：四次真实 OOM、两次小额度流式成功、18 次提高额度后的正常执行。
源每次只初始化一次、完整正常执行输出恰好 200000 行，失败及成功之后活跃源均为零。
OOM 来自原生分配，不是 mock 成本拒绝、预算截断或人为抛错。

## 同图随预算切换

另以 64 个 BIGINT 列、200000 行的 producer 和两个 Hash Join consumer 构造固定图，
零/正常可选预算各一图；producer 基数和 schema 来自实际服务，不修改估计或模式枚举。
原生 fanout 物化预算为 operator memory limit 的一半：192MB、512MB、192MB 三阶段
自然选择 streaming、materialized、streaming，每阶段重复执行两次，共 12 次。
每次比较独立常量 oracle 的全部两行两列，并核对源初始化、完整人口、consumer 注册及 working table。

失败回归复现四处残留：最后流式阶段结果和模式正确，但 working table 仍有上一阶段的 200000 行。
`CTEGlobalState::ResetState` 原先只在非流式分支清空集合；将存在的 working table 重置移到分支之前，
使流式分支也释放不再使用的数据。保留无 working table 的流式构造能力，不强制改变模式，也不提前清理仍在执行的查询。
该集合的实际存储字节数未单独测量，不能用 schema 宽度估计冒充实际泄漏量。

## 验证与范围

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_runtime_memory_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_runtime_memory_v1/identity.json)。
最终两项定向通过，完整当前 CBO **586/586、0 跳过、144 秒**，原生 CTE 定向 **16/16、0 跳过、4 秒**。
原生门包括 15 份 SQL 和一项流式 API；没有以 CBO 固定图单独替代默认原生路径。
156 份相关源码/测试、7 运行文件、17 参考在两门前后相同，原有 43 份工作文件保留，范围格式及 diff 检查通过。
参考沿用既有读取快照，不宣称统一上游版本或完整依赖闭包。
最初 RANGE probe 被现有 table-in-out scan snapshot trait 拒绝，测试改用已支持的四行表；没有放宽该边界。
由于修改了通用原生 CTE 重用状态，本切片需要重新运行完整 CBO，并覆盖原生 CTE 预备、流式、buffered/cycle、Hash Join、保序、运行时过滤、DML、compact/spill 及流式 API。
这些门不替代 A6 的完整默认/配置、并行、重绑定、产品及性能验收。

测试不宣称并发资源拒绝、允许落盘后的所有外存路径、任意结果格式或跨重绑定均已闭合。
完整模式相关成本校准、独立 consumer 完整要求、重扫/物化、未知统计与其余生命周期范围保持待办。
CTE 主入口仍未开启，Task 7–10、全 A5/A6 及末尾整分支 review 继续有效。
