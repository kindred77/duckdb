# 移除 Recipes 验收记录

[返回专项入口](README.md) · [冻结基线](r0_baseline.md) · [验收门与覆盖矩阵](acceptance.md)

## 验收结论

| 验收门 | 结果与依据 |
| --- | --- |
| G1 物理选择 | 通过。根选择和反例定向通过，八个样本的阶段、成本和实现前序一致 |
| G2 构造覆盖 | 通过。34 个在册实现逐族关联实际构造，RocksDB staged 扫描和过滤使用真实扩展执行 |
| G3 产品行为 | 通过。真实客户端、非 CBO 准入、语句包装、生命周期与依赖回调对照通过 |
| G4 旧路径退出 | 通过。提交树的生产与测试引用核对为零，候选 ID 不再承担参数寻址 |
| G5 性能与资源 | 通过。旧路径和 ID 查表清零，冻结样本未出现可归因的超噪声回退 |
| G6 交付完整 | 通过。固定 Linux 验证、提交树独立语法编译、覆盖、清理及回退记录齐全 |

## 源码与验证范围

| 检查点 | 源码 | 验证 |
| --- | --- | --- |
| 初始基线 | `29b22092dcf` | 120 和 46 项定向通过。保留原 Q16 预算失败 |
| 切换前对照 | `4e672006b25` | R3 50 项 CBO 对照与 2 项真实 RocksDB 双构造对照通过 |
| 产品入口切换 | `1a3a653f1d6` | 255 项定向通过，零跳过 |
| 候选参数迁移 | `3c8aa8c5cd3` | 209 项定向通过，零跳过 |

Linux x86_64，GCC 13.3，RelWithDebInfo，启用 RocksDB。运行产物包含 CLI、共享库、测试驱动、CBO bundle、RocksDB 扩展与 RocksDB bundle，按阶段核对 SHA-256。各阶段运行使用相同的预存工作区改动。另将 `3c8aa8c5cd3` 的 `src` 独立导出，对 CBO、物理构造和执行接口的三个生产编译单元通过原构建参数的语法编译，核对提交代码及头文件独立性。[性能数据与运行身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/cbo_remove_recipes/r6_results.json)。

## 选中计划、构造与客户端

| 覆盖族 | 搜索和抽取证据 | 执行证据以及保留的原生行为 |
| --- | --- | --- |
| 扫描、DummyScan、空结果 | `cbo_first_path`、`cbo_plan_selection` 核对选中来源、列序和空 schema | `cbo_physical_builder` 核对扫描依赖和错序回调；R3 独立输入对照 |
| Filter、Projection、Unnest | `cbo_fragments`、`cbo_plan_selection` 校验布局、重复列、局部引用和物理槽 | 固定执行及客户端结果。恒等投影可省略，排列由显式投影实现 |
| Hash Join、Nested Loop Join、Cross Product | `cbo_plan_selection` 固定同一逻辑 Join 的两个内核；`cbo_join_rules` 区分物理槽与优化顺序 | `cbo_physical_builder` 验证两种内核实际列方向和行值；保留相关 MARK 元数据 |
| Hash、Ungrouped、Perfect Hash、Partitioned Aggregate | `cbo_physical_candidates` 核对最终表达式、统计对、分组范围和来源证明 | `cbo_physical_builder` 和 R3 固定候选执行，保留分组、提取和原生合法性判定 |
| ORDER、Streaming Limit、LimitedDistinct | `cbo_plan_selection` 核对同组 enforcer、排序方向与列布局；`cbo_physical_candidates` 校验 LIMIT 许可 | 普通排序和同组排序使用既有内核；越界布局、offset 警告和早停合约分别覆盖 |
| 六种集合运算 | `cbo_setops`、`cbo_setop_layout` 核对物理槽与合并后列位 | 保留原生连接、去重和辅助窗口；重复、NULL、ALL 重数及多路 Union 有独立结果 |
| Window | `cbo_window_finalize`、`cbo_window_input_layout` 校验最终程序和恢复后的输入 | `cbo_window_fixed` 执行固定模式，核对窗口值、恢复投影和原有调用时序 |
| Sample、Sample Scan | `cbo_physical_candidates` 与 `cbo_sample_state_lifecycle` 校验常规与下推的种子、来源、limit mode 和生命周期 | 实际 SYSTEM 下推和独立受控数据执行 |
| TopN、TopKey | `cbo_top_key_state` 校验选中配对、程序绑定、动态过滤接收者及错配拒绝 | 保留两种固定程序、单次执行状态、重复执行和目标失效行为 |
| Staged Table Scan、Staged Filter | `rocks_scan_staged_plan`、`rocks_scan_staged_filter` 验证真实来源、完整谓词及紧凑列证明 | R3 对照两种构造，R4/R5 走实际产品入口；合法链融合，零列仍为零列 |
| Table In/Out | `cbo_a58_table_in_out` 验证选中 Table Function 输入、局部投影与列绑定 | 独立解析输入；实际行值及复用通过 |
| Materialized CTE、Column Data Scan | `cbo_plan_selection` 与 `cbo_physical_builder` 校验 producer 作用域、列级重排和引用 | 生产者在其合法作用域共享，消费者分配独立绑定；保留检查提前返回、重复及副作用行为 |
| EXPLAIN、PREPARE | `cbo_client` 与 `cbo_physical_builder` 核对选中实现、逻辑视图和内计划所有权 | 覆盖 SQL、optimized-only、ANALYZE、缓存计划、重绑及延迟构造 |

父记录实际持有的 child、共用记录的多槽展开、零预算已有胜者、错误请求或阶段、过期记录、取消及错误参数均有独立对照。生产路径测试覆盖 CBO 开关、准入、普通规划器及检查路径零最终依赖回调。[覆盖用例及期望](r0_baseline.md#34-个实现标签与原生入口)。

## 清理和回退

产品路径沿 CostContext → 选中物理树 → 固定物理构造执行。旧逻辑/配方双结果、根相对路径回放、节点地址索引、候选 ID 参数表、旧入口和兼容构造重载均退出。保留查询内受限的创建去重、独立规则片段抽取、已有局部原生 program 和三类按需逻辑访问。逻辑访问分别服务于抽取时冻结依赖实际输入的 TopN／TopKey 程序、构造时预检与列解析，以及 EXPLAIN 和逻辑检查。普通语句只按物理槽递归构造，不再按逻辑类型重选算法。

与 GPORCA 对齐的是物理实现进入 Memo、按请求选定孩子并定价、沿最终成本记录抽取，以及规划和执行构造职责。DuckDB 继续使用原生绑定、类型、程序与执行对象。H=1 是本次边界。Windows、其他原生平台及分布式路径无本次运行结果。原 Q16、DISTINCT/AVG 及原对齐专项的成本和覆盖问题保留原归属。

若需回退，先撤销 `3c8aa8c5cd3` 的参数迁移，再按需撤销 `1a3a653f1d6` 的产品切换。切换前检查点为 `4e672006b25`。

## 八个固定样本

沿用 R0 六类输入。以 R3 的同机切换前产物分别与 R4、R5 交错 ABBA。每个独立进程预热 3 次，保留 7 次，包含非 CBO 对照。各样本的选中实现前序、成本、阶段结果、阶段可选工作和原生节点数相同。Join 聚合及深链 8、16 层按基线在 300000 可选工作内保留 incumbent。mandatory work 继续单独记录。

| 样本 | R4 相对切换前配对中位差（ms） | R5 相对切换前配对中位差（ms） | 路径元素，切换前 → R4 | 参数查表，切换前 → R5 |
| --- | ---: | ---: | ---: | ---: |
| 短计划 | −6.615 | −2.948 | 1 → 0 | 37 → 0 |
| 宽 UNION | −0.463 | −2.720 | 9 → 0 | 128 → 0 |
| Join 聚合 | +5.622 | +3.953 | 17 → 0 | 1143 → 0 |
| CTE | −0.043 | −12.669 | 26 → 0 | 323 → 0 |
| 非 CBO 对照 | −0.002 | +0.040 | 0 → 0 | 0 → 0 |
| 深链 4 | −0.093 | +0.547 | 45 → 0 | 450 → 0 |
| 深链 8 | −3.835 | +2.070 | 153 → 0 | 2526 → 0 |
| 深链 16 | +4.981 | +0.763 | 1225 → 0 | 2450 → 0 |

正向配对中位差均落在同轮两侧较大的 IQR 内，没有样本在两个配对块均出现超噪声回退。各样本的进程峰值 RSS 未增加。R5 注册次数与切换前相同，查询返回后存活参数记录为零。Join 聚合、CTE 的峰值存活记录分别从 329 降至 319、从 119 降至 89。其余样本峰值记录数持平。参数对象本体和直属 vector 容量的字节下界下降，引用的程序、统计对象和分配器成本由进程 RSS 另行观察。选中程序复制次数保持一致。普通 CBO 样本的临时逻辑视图为 1 次，需要 TopN／TopKey 冻结的两档样本为 2 次。以上结论限于固定样本与本机配置。

首次独立测量探针编译命中计数器插入位置错误，修复后原冻结输入及三个运行库指纹保持一致。失败轮未产生样本。有效轮的逐项 IQR、原始记录目录、编译和运行产物身份见[数据记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/cbo_remove_recipes/r6_results.json)。
