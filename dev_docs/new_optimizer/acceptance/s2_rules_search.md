# S2：原生规则与有界搜索验收（已验收）

S2 阶段退出门已通过；S3、S4 尚未验收。以下仅证明规则与逻辑搜索阶段，不代表完整可执行新 CBO。

## 当前成果

| 工作包 | 当前状态及证据 |
| --- | --- |
| 共享预算、稳定任务 ID、FIFO 与依赖 | 已实现；调度专项和默认回归见 `artifacts/s2/scheduler_verification.json`，copy/move 合同另有 RED→GREEN。 |
| 原生 Memo 绑定枚举 | 不展开整树；保留别名边界、支持 child 组合枚举，覆盖停止、预算、取消、回调错误和禁止遍历中修改 Memo。 |
| 规则注册与版本失效 | 冻结注册表、RuleId、只读上下文、开关、任务暂存及触发记录；新增/合并/开关变化后重新调度；拒绝重入和失败搜索重用。 |
| 单节点候选 | 类型/作用域/输出映射/occurrence 校验；原方案保留，提交失败回滚。 |
| 多节点候选 | 独立临时表达式 ID 与既有组引用；拒绝前向引用/未使用节点；根合并、配额及原生错误采用整体回滚。 |
| 原生快照扩展 | aggregate/order/limit 字段级复制及语义比较；NULL、重复值、collation、分组集合和聚合过滤有 SQL 对拍。 |
| 标量准备 | 独占新输入上复用 ExpressionRewriter/ConstantOrNullSimplification；前置 secure view 统计权限分析；遵循既有开关，计 mandatory 工作。 |
| 聚合变换 | 已连接有界完整绑定片段与多节点 sink，原聚合及 state export/combine/finalize 方案共存；不复制/重新导入原扫描；下推方案已实际执行。 |
| Join 备选 | 已接入原生 QueryGraph/CD-C/hypergraph 服务，在至多 8 个扫描的闭合纯 INNER 区域枚举多个合法方案；对三表各候选执行结果及列布局对拍。 |

新框架使用 DuckDB 原生类型、算子及表达式服务，自行实现控制流；GPORCA 只作机制参考，未复制其产品代码。来源指纹及许可证据见 `artifacts/gporca_linux/README.md`。

## 已执行验证

- 先前注册/traits/标量切片：标准 `[cbo]` 63 用例 / 736 断言；完整默认回归 9347 passed、218 require skipped、19 partially skipped，131 秒，退出 0。范围和源码/二进制指纹见 [registry_verification.json](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s2/registry_verification.json)。
- 原生聚合服务：3 新用例 / 49 断言；从 12 个既有 SQL 文件精确登记运行，11 完成、1 require tpcds skipped，2725 断言，另有 2 个既有 mode skip；见 [文件清单](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s2/aggregate_native_tests.txt) 与 [运行日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s2/aggregate_native_green.log)。
- 最新 CBO 专项：70 用例 / 821 断言全部通过，包含多节点提交的真实取消与内部错误回滚；见 [candidate_plan_green.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s2/candidate_plan_green.log)。
- 前一切片默认回归：9354 passed、218 require skipped、19 partially skipped，164 秒，退出 0，运行期间源码/二进制未变化。状态和指纹见 [candidate_plan_verification.json](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s2/candidate_plan_verification.json)，不能复用此前切片的默认回归来证明当前版本。
- 使用 `.cache/prepare-venv` 执行定向格式检查及 `git diff --check`；typos 不可用，明确跳过拼写检查。

原生规则第一轮为 83 用例 / 1222 断言，默认回归 9367 passed，218 require skipped，19 partially skipped，194 秒，退出 0（`native_rules_verification.json`）。

此后新增残余谓词和聚合异常作用域回归，实际发现并修正了普通 HUGEINT SUM 下推的提前溢出；原查询成功而候选实际报错，见 `aggregate_fallible_update_red.log` / `aggregate_scoped_proof_red.log`。安全门要求原始声明不报错且实现未携带上层特化，保留普通 INTEGER SUM 正例。当前专项为 85 用例 / 1373 断言（`native_rules_safety_green.log`），该修正版本完整默认回归 9369 passed、218 require skipped、19 partially skipped，164 秒，退出 0，源码和二进制未变化，见 `native_rules_safety_verification.json`。

所有标准测试源码保持接入 CMake，没有使用临时源过滤、跳过宏或空 registry 实现。

## 阶段退出门核对

| 原实施方案要求 | 实际证据 | 判断 |
| --- | --- | --- |
| 规则类别/ID、原生 matcher、child Group 与映射 | `cbo_rules.cpp`：枚举与显式笛卡尔集合、别名置换、冻结注册及候选记录；不创建 ORCA pattern operator | 已证明 |
| 标量准备和必需 lowering、NULL/排序/volatile/异常/函数身份与 secure view | `cbo_rules.cpp` 原生规范化及 secure view 次序；`cbo_memo.cpp` 与 SQL 语料的函数/嵌套/NULL/collation；Planner 仍负责 mandatory lowering | 已证明 |
| partial aggregate 合法性/生成与收益门分离、原结构保留 | `cbo_aggregate.cpp` / `cbo_native_rules.cpp`；真实 SUM 提前溢出 RED 与安全检查，原形态和下推形态实际执行 | 已证明（范围如下） |
| Join 图合法性和多个候选 | `cbo_join_rules.cpp`；原生 CD-C/hypergraph，逐候选结果对拍，残余过滤与原扫描身份断言 | 已证明（范围如下） |
| 确定性依赖、重触发、循环/终止、增量失效 | `cbo_scheduler.cpp` / `cbo_rules.cpp`；late insertion、外部合并、开关变化、完整绑定依赖去重 | 已证明 |
| 关闭/禁用、共享预算、中断、错误独立传播 | 调度/候选/原生规则测试包含零额度、耗尽、真实取消、内部错误和提交回滚，SQL 驱动关闭规则断言零候选 | 已证明 |
| 相关/异常/副作用语义 | Memo correlation/occurrence；聚合相关参数拒绝；volatile/random、可抛错 cast、HUGEINT 溢出与 SQL 相关标量子查询对照 | 已证明当前边界 |
| 完整查询组合/最终抽取/结果元数据 | `cbo_extraction.cpp` / `cbo_sql_driver.cpp`，实际选中两类新规则，列名/类型、置换及零可选额度抽取 | 已证明 |
| 交付文件、来源、构建及默认回归 | 全部源码接标准 CMake；参考来源只读且无复制产品代码；最新完整回归 `s2_final_verification.json` passed | 已证明 |

当前聚合模式为 aggregate→comparison join→两个 GET；Join 为至多 8 个 GET 的闭合纯 INNER 区域，按原生合法性拒绝外连接、volatile/可抛错谓词及不完整输出投影。超过边界不生成该候选，原形态保留；这不等同于无限规则/算子覆盖。已去相关化为当前原生支持节点的 SQL 可经新逻辑路径，其余节点在驱动 Memo 前明确选旧路径。S5 负责扩展算子/入口覆盖。

S2 没有可行物理候选/成本选择器；无物理 incumbent 时不会报告预算回退成功。测试驱动的固定逻辑选择只验证语义，不是产品物理策略。S3/S4 仍须完整实现并验收。

## 整查询闭环（等待最终回归）

固定逻辑选择抽取和 `rule_semantics.test` 已实现，测试专用 SQL 驱动实际执行选中的聚合与 Join 组合；不是产品 CBO 入口，也没有宣称物理成本选择。当前专项 94 用例 / 1585 断言通过，见 `artifacts/s2/extraction_sql_green.log`。根列置换真实 RED 后改为当前 Binder 分配 ID 的显式投影，修复后优化器启用情况下执行通过。

完整默认回归正在执行（session `56753`），见 `artifacts/s2/extraction_sql_verification.json`。上文尚未完成项中的抽取/SQL 驱动/规则组合已有证据，最终需该回归及逐项阶段审计才关闭 S2。

最新补充相关 SQL 后专项为 94 用例 / 1610 断言，见 `artifacts/s2/correlation_corpus_final_green.log`。完整默认回归 session `79350`，`s2_final_verification.json` 尚待终态；此前 `extraction_sql_verification.json` 已证明 9378 passed、218 require skipped、19 partially skipped、158 秒且身份未变化。

## 最终结论

`s2_final_verification.json` 为 passed：94 专项用例 / 1610 断言；完整默认回归 9378 passed、218 require skipped、19 partially skipped，162 秒，退出 0，源码及二进制未变化。受测文件 hash、命令、跳过的代理变量名和原始日志均保留，未修改全局环境；定向格式检查及 `git diff --check` 通过（typos 未安装，明确跳过）。所有退出门如上逐项通过，S2 已验收。S3/S4 仍待实施，目标保持 active。
