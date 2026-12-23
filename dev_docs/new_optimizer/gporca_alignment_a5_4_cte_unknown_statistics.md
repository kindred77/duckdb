# A5.4：未知基数 CTE 的统计、准入与原生所有权

更新：2026-12-10。范围为受支持非递归 CTE 的未知源基数验证；Task 6 / A5.4 与 A5/A6 整体未完成。

## 合同

本切片只扩充测试，没有修改生产统计、搜索、成本或执行逻辑。
既有可控源实际输出 200000 行 BIGINT/VARCHAR，每第 17 行字符串为 NULL，其余字符串长 64 字节。
注册时不提供 cardinality 回调，不向 Memo 注入人工统计或把实际输出行数交给规划器。
源仍提供独立执行状态和真实的 bind-data Copy；明确声明复制能力，沿用公共入口的既有保护。

真实绑定计划的 CanOptimize/ShouldOptimize 必须接纳；实际 Memo/Engine 选择满足以下检查：

- producer 源及每个 consumer 的 current/baseline 行数仍未知；其成本保留 statistics_unknown。
- 根成本保留未知统计、估计内存及延后准入标记，不以回退估计承诺硬资源安全。
- require_known_memory 请求拒绝；普通预算保留可执行计划，零可选工作预算仍不消费可选额度。
- 优化/提取不初始化或执行源。

固定图由选定配方提取并通过原生 builder 构造，随后释放 Memo/Engine/绑定对象；预备语句拥有物理图与 CTE 状态。
重复 Execute 会重新初始化执行状态，不把这一能力声明为查询内 rescan/replay/mark_restore。

## 实际执行

三种原生模式 × 零/200000 可选工作预算 × 查询线程 1/2，共 12 组合。
每组合使用 128MB、禁止临时落盘；不强制修改模式或统计。单 consumer 聚合、双排序 consumer、聚合加排序 consumer 分别形成 streaming、materialized、hybrid。

每图执行三次，共 36 次；collector 每次核对同一物理根，完整结果类型/元组与独立常量或 VALUES oracle 相同，包括 NULL 和非空字符串。
核对实际模式、consumer 注册无累积/未决、working table 的零行或完整人口，以及每次 producer 恰好输出 200000 行、活跃源归零。
每组合另经正常 Connection 查询同一 SQL 一次，共 12 次；debug_enable_cbo 开启，参数与配置不变，结果及源初始化次数正确。
共 48 次执行，每组合源恰好初始化四次；释放全部结果和预备计划后，buffer 使用回到构造前基线。

首次测试中统计、固定图及所有权检查通过，但公共接纳检查失败：测试源实现了 Data::Copy，却未声明 supports_bind_data_copy。
现补齐测试源的真实能力声明，未放宽生产保护。首次正常查询走原生回退，因此不把它们计为 CBO 客户端验证。
该修正属于 fixture，不制造生产功能 RED 或生产修复声明。

## 验证与边界

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_unknown_statistics_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_unknown_statistics_v1/identity.json)。
最终定向一项通过、0 跳过、2 秒；CTE 联动 37 项通过、0 跳过、11 秒，计数重叠。
156 份相关源码/测试、7 运行文件、17 参考在联动门前后相同，原有 43 份工作文件保留；范围格式及 diff 检查通过。
相对前一切片，仅本测试源码与测试 bundle 改变；生产源码、其他运行文件和参考快照不变。
联动门覆盖共享 helper 的既有生命周期、资源、固定构造、提取、属性、统计、重优化及客户端用例，没有机械重复上一切片 148 项、完整 CBO、默认/配置或性能门。
参考沿用既有读取快照，不宣称统一上游版本或完整依赖闭包。

本切片证明以上形态在未知源基数下保留统计/资源不确定性并正确执行，不证明任意未知估计均准确，也不承诺任意数据量或模式都能在 128MB 内执行。
其他未知列域、相关/递归/特殊入口、所有物化 owner 变体、并发关闭、阻塞 I/O、外存及结果格式仍需按覆盖矩阵验收。
Task 7 实际阶段策略、Task 8 全族迁移与旧代码退出、Task 9–10 完整产品门、成本校准及最终整分支 review 继续有效。
