# A5.6 E3 共享候选的规划工作

2026-12-15。承接[原生客户端 ABBA](gporca_alignment_a5_6_cse_client_measurement.md)的规划预警，核对候选、Memo 工作量与 GPORCA 的登记路径。

## 定向观察

[诊断程序](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/probe.cpp)使用同一原生优化器 API 做两种观察。完整入口调用 `CostBasedOptimizer::Optimize`，要求搜索完成、物理图生成成功，再读取 `GetInfo()`。隔离入口保留原生输入准备、Memo、统计、物理候选及分阶段搜索，仅将规则表限制为 Projection、Aggregate 的 CSE 规则，另外读取 `SearchBudget` 的分项计数。两种观察都切换 CSE 规则和剪枝。隔离入口未登记过滤规则，因此高选择性查询保留独立 Filter，完整入口可以把过滤推进扫描。两者各自比较开关，分别解释其搜索行为。

输入复用客户端语料的单行 4 字节短串、单行长串过滤、长串聚合及无重复对照。使用同一现有 Linux RelWithDebInfo 优化库。源码头 `94a619f3d8091e5af97c16323cdfb0c16009936d`，库 SHA-256 为 `99afc23dd77d738147b33a16b27d419129ad0dffaec1ba15f7673ba11493ba61`，已有工作区差异的 SHA-256 为 `e38edcfd65d94445eff4aedfe3b62772a30c3be85d0190eeb437986b6c40b632`。单线程、256 MB，记录确定性预算计数。客户端页另有逐行结果校验和计时。

下表为启用剪枝时完整入口的结果。A 禁用 CSE，B 启用。

| 查询 | 可选工作 A → B | 必需工作 A → B | 逻辑候选 A → B | 登记组 A → B |
| --- | ---: | ---: | ---: | ---: |
| 单行短串 | 431 → 981 | 1,015 → 1,770 | 0 → 1 | 2 → 4 |
| 单行长串过滤 | 917 → 1,779 | 2,078 → 2,681 | 1 → 2 | 4 → 6 |
| 嵌套长串聚合 | 1,147 → 2,201 | 1,519 → 2,367 | 0 → 1 | 3 → 5 |
| 无重复聚合 | 1,147 → 1,301 | 1,519 → 1,519 | 0 → 0 | 3 → 3 |

短串新增的候选落选，最终成本与禁用侧一致。单行长串和嵌套聚合增加了共享候选并选出更低成本。关闭剪枝复测保留各侧的选择和候选数。无重复对照增加 154 个可选工作单位，既未增加逻辑候选，也未改变登记组数、物理图或必需工作。

隔离入口的短串对照增加的可选工作按 MATCH、GENERATE、INSERT、CONTEXT、DEPENDENCY、SCHEDULE 分别为 15、203、8、60、18、38。嵌套长串聚合分别增加 20、331、20、80、19、40。GENERATE 包含标量匹配后的生成以及物理候选和定价准备。现有计数能够区分新增工作所在的预算类别，具体函数的耗时占比继续待测。新增组数包含已并入目标组的临时根。

## 登记改造及验收边界

[当前 Memo](../../src/optimizer/cbo/memo.cpp)的 `InsertEquivalentPlan` 和 `InsertEquivalentExpression` 都先走普通表达式登记，再合并结果组与目标组。对全新结果，合并保存所有组的回滚状态，确认求值出现、相关域、输出及依赖约束，然后调用 `RebuildExpressionIndex` 重建索引。CSE 增加一层计算投影，因此三个正例各新增两个组，一组承载共享计算，另一组是随后被合并的候选根。全局索引重建发生在候选比较之前，落选的短串也承担这项工作。该过程的函数耗时需要独立观测，表内预算计数覆盖的工作更广。

本地 GPORCA 参考 `af834b1187d219fbdaffe86ffe7f35c1d03c6a23` 中，`CEngine::PgroupInsert` 对中间节点递归登记并复用绑定叶，随后把规则的目标组交给 `CMemo::PgroupInsert`。新根表达式直接登记到目标组，已存在的匹配交由原有归并流程处理。对应的通用改造落在 Memo 登记层，由 CSE 和其他等价规则共用。

首批验证全新根、完整类型与输出坐标恒等、无环的情况。直接登记前复核求值出现和相关域，成功后发布成员、反向依赖、逻辑性质及晚到绑定失效。中间节点登记、预算中止、异常及回滚应是同一原子操作。遇到已有归属、非恒等输出坐标或需要同余归并的候选，继续走相应归并证明。验证同时覆盖同输出别名、交换槽位、volatile、错误传播和相关域的边界。

实际性能验收要求在两个单行控制中核对候选与成本、紧内存下的选择和独立候选、剪枝开关、无关组和表达式的重复处理量。验证同一个正例少建一个临时根组并避免当次全局索引重建，再用原客户端 ABBA 和 Unicode 留出检查规划及墙钟。当前仍需实现登记改造和验证这些条件。

## 重放和原始记录

按本机温控要求用单个编译进程，编译与运行串行。以下在仓库根目录重放。输出列 `production` 后依次为可选工作、必需工作、逻辑候选、登记组、表达式、优化上下文、剪枝数及成本。行 `incumbent` 后是六类可选工作和必需工作。行 `isolated` 先记录规则候选、登记组、表达式、优化上下文、剪枝数和成本，再记录相同的预算列。诊断覆盖四个查询、CSE 开关及剪枝开关，两个规划入口各执行 16 次。

```bash
work=$(mktemp -d)
c++ -O1 -DNDEBUG -std=c++17 -Wl,-rpath,"$PWD/build/reldebug/src" -I src/include \
  dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/probe.cpp \
  -L build/reldebug/src -lduckdb -o "$work/probe"
taskset -c 0 "$work/probe"
```

[原始计数](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/work.tsv)
