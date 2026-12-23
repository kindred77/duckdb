# A5.4：SEMI/ANTI 外部统计

范围：单纯比较 Join 的 SEMI、ANTI、RIGHT_SEMI、RIGHT_ANTI 统计派生与 CostContext 传播，不扩展相关 SQL 的执行准入。

## 原生服务与保留侧

INNER 的本地 Join 后参数 Filter 不能用于 SEMI/ANTI，尤其 ANTI 的不匹配行需要由原生 Join 估计。此切片将四种类型直接交给已有完整 Join 统计服务；外部参数只作为统计副本中的隐藏列添加到保留侧。SEMI/ANTI 为左侧，RIGHT_SEMI/RIGHT_ANTI 为右侧。

沿用词法深度、原始绑定、类型和统计版本校验；单次调用的参数当前域至多为一，总体域来自显式外部快照。输出仍为原始保留侧布局，隐藏参数不进入输出，也不乘外部人口。所选两侧孩子的完整统计分别供 current/baseline 原生派生。

原生 Semi/Anti 域覆盖、残余条件降级、空匹配侧处理和语义上界均不修改，不新增估算公式。带 duplicate-elimination 声明或额外 Join expressions 的特殊形态继续拒绝；LEFT/RIGHT/OUTER/MARK/SINGLE 的外部条件仍未接通。参数在原生服务无法形成受支持域比较时沿用其保守降级，不宣称任意条件都能精确估算。

## 测试合同

一个真实 NativeStatisticsProvider 用例含 16 组合：四种 Join × 深度 1/2 × 空/非空匹配侧。保留侧 current 60 行、baseline 120 行；显式参数总体域 50，匹配侧受支持域分别 5/10，独立字面预期为 SEMI 6/24、ANTI 54/96。当前匹配侧明确为空时分别 0/60。外层人口 100/200 不乘入结果。

同一用例另经实际双孩子 CostContext 派生并核对独立统计对、原始输出及硬上界；原始孩子与外部快照保持不变，可选搜索额度为零。原有明确拒绝用例继续覆盖尚未支持的五种外部 Join 语义。

参考 CLogicalLeftSemiJoin / CLogicalLeftAntiSemiJoin 分别从两个选定孩子派生完整 Semi/Anti 统计，而非先 Inner 再 Filter；参考中的外部统计数组参数未使用。实际估算继续使用 DuckDB 原生 helper，不导入 GPORCA 依赖。两份参考单独冻结，不冒充统一上游版本。

Task 6 尚未整体关闭：其余必要相关形态、原生重扫/物化及生命周期边界继续核对；A5.5 保持已验收。测试为统计服务证据，不作为新增物理执行、候选排名或 A6 性能验收。

## 验证记录

构建通过后，新用例在旧服务实际出现 48 处拒绝失败；接通后定向一项、16 组合通过。相邻原生统计、统计对/子请求、聚合、物理候选及搜索消费者共 **206 项通过、0 跳过，27 秒**，与定向计数重叠。验证前后 160 份源码/测试、7 份运行文件与 24 份参考身份一致，原有 43 份工作文件保持，定向格式及 diff 检查通过。见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_outer_semi_statistics_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_outer_semi_statistics_v1/identity.json)。

未修改原生 helper、头文件、成本、调度或构造，不机械重跑完整 CBO、默认/配置及性能门；此前 613 项完整门属于其原验收纪元。

后续状态：[Outer/MARK/SINGLE 外部统计](gporca_alignment_a5_4_outer_preserved_statistics.md)已接通普通形态，替代本文历史切片中这五种类型的拒绝边界；特殊形态与 SQL 准入保护仍保留。剩余范围以[最新 Task 6](gporca_alignment_a5_a6_plan.md)为准。
