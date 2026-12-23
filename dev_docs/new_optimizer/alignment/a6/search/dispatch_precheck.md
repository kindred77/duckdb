# 规则完成检查前移与静态根适用性

状态：本切片已验证；完整 A5/A6、Task 8–10 继续开放。见[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_dispatch_precheck_v1/result.json)。

已完成应用的精确读集检查现在发生在变换 Job 创建前。只有无动态 Promise、无规则/策略/外部局部限额的布局或过滤性质规则执行这项前置检查；新成员、别名、输入性质变化仍使其失效。同一 Memo 版本内记录本次验证结果，避免分派与执行重复读取；阶段重置清除检查点。旧 Job 的版本与孩子闭包保护保留。

列生命周期原有 Promise 只检查 Projection/Aggregate 类型，现作为规则的静态 root_types 与绑定模式共同参与分派。其他动态 Promise 的执行位置不变。原生算法、候选家族、生产预算和成本系数保持。

两个新测试先复现空转 Job，再通过；同时验证新孩子替代、局部额度、阶段重置及 Filter 子树中的 Projection 仍获调度。独立定向：**ran tests: 49 passed, 0 skipped in 8s**；完整 CBO：**ran tests: 746 passed, 0 skipped in 187s**。六份公共 SQL 的默认及 warnings/serializer/disabled/verification_projection/verify_column_bindings 配置均通过。原 DISTINCT 第431行与 AVG 第38行失败保持，失败后的语句不宣称已验证。

含待完成 Join 统计的完整闭包工作从792654降为758336，减少34318。组/表达式/上下文/候选规模保持249/746/206/728；调度变化导致中间 ID 与生成 Binder 编号改变。已输出的215个活动逻辑表达式和成本依赖图在编号重命名后相同，并验证全部打印绑定引用存在全局一一映射；根候选与最终计划完全相同。原始比较差异与归一化比较均留档，不将此诊断当作全部候选执行或完整框架穷举证明。这个完整闭包仍高于原300000工作上限；严格预算集成门继续开放。

独立发布验证暂存三份本任务的待完成 Join 源码/测试，发布后按字节恢复；其失败和全族范围继续跟进。规则定义与私有检查点布局变化，旧覆盖诊断程序须重编译，不能混用历史二进制。20535项源码、10项运行输入在独立验证期间稳定，原290份工作保留；完整提交树构建及最终整体审查仍待完成。

推送时远程已更新至 `a40199d1efc`，已无冲突合并 RocksDB 资源/维护/行组默认值改动；12份源码差异均归远程存储路径，当前CBO构建目标无需重编，10项已验收运行输入字节不变。合并后50项规则/生命周期及公共SQL回归通过，原290份工作保留。见[集成记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_dispatch_precheck_remote_integration_v1/result.json)；不将此前完整746项纪元改写为合并后全量验收，也不宣称本机已验证远程RocksDB平台范围。
