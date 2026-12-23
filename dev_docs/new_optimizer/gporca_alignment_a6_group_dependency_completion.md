# Group 探索完成证明的依赖与生命周期

状态：本局部闭包切片已实现并通过所列验证；完整第1–6项继续开放。[结果及原始记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_group_dependency_completion_v1/result.json)。

参考本地 GPORCA 的 CGroup::SetState、CJobGroupExploration::FScheduleGroupExpressions、CJobGroupExpressionExploration 及 CEngine::FinalizeExploration/CompleteExplorationBindings。组和表达式拥有搜索状态，初始 Job 与晚到绑定收尾通过同一变换路径协作。适配将局部闭包证明放入 Memo 会话状态，避免无关逻辑插入使整棵已完成子图再次收尾，不另设一套原生结果缓存。

证明记录组实例与逻辑依赖版本，仅在身份未变且无全局依赖时保留 EXPLORED。IMPLEMENTED/OPTIMIZED 和优化请求不跨全局版本复用。MEMO_VERSION、统计依赖、动态 Promise、额外过滤来源及规则/策略限额保守依赖全局状态；父表达式继承孩子依赖，未知或循环保守处理。阶段、会话清除与原变换版本保护保持。证明遍历计入 CONTEXT，已确定全局依赖时不再读取其余孩子或成员。

实际 RED 为8层过滤子树在无关插入后仍消耗69 CONTEXT，两种局部读集均失败；最终该控制及规则限额重试通过。裁定：不限额时已完成的局部闭包，在无关插入后仍然完成，后加较小额度不要求重新探索。两处旧测试预期相应更新，但回调数、绑定变化后的外层限额 STOP/THROW/恢复、优化请求表失效、归并后重建及新旧统计身份断言全部保留。新增注册器控制验证最多保留探索状态、相关成员变化失效及会话隔离。新增测试曾错误请求逻辑表达式进入 OPTIMIZED，按原合同修正为表达式止于 IMPLEMENTED、仅组进入 OPTIMIZED，未放宽生产限制。

最终定向73通过/0跳过，覆盖规则、探索、调度、有限闭包、组请求及大输入SAMPLE。首轮完整CBO765通过/3失败：原Q16预算、旧组请求状态预期及双线程SYSTEM SAMPLE固定种子比较。修正组请求预期并短路已知全局依赖的多余遍历后，最终完整CBO767通过/1个原Q16失败/0跳过，196秒。完整门的必要性是Memo会话状态及公共头文件改变影响所有族的实现/优化入口，定向过滤不足；最终重跑由实际生产路径修改触发。SAMPLE隔离及最终轮通过，首轮pushdown=true、额度1000000的SYSTEM42不稳定结果仍未解释，不删除断言、不冒称已修复，继续纳入全族迁移及产品验收。

最终强制CBO的原DISTINCT为22通过/1个第431行失败，AVG为0通过/1个第38行失败；失败后未执行后缀不算覆盖。原Q16 300000完成门在两种剪枝模式下仍失败，所有原预算及计划断言保持。

重新编译当前生产包装的公开Q16观测程序，首份完整工作541215，比前基线533539增加7676；短路后536055，减少5160，但仍比前基线增加2516。全部打印图、局部成本、已选子成本DAG、触发、根计划、最终选择、空间及全局绑定双射一致。本SQL的保守全局路径没有复用收益，新增证明存在开销，不宣称Q16提速或预算门通过。诊断2000000额度仅用于完整观测，不改变产品预算，不证明全产品属性或执行。

源码20538项、运行输入10项、参考4项在最终验证期间稳定，原290份工作保持。单编译进程、双CPU亲和性、89°C保护，测试worker1/maxthreads2/retry0，无sanitizer。定向尾段与Q16诊断曾因未先观察会话终态而重叠，均已结束且温度低于89°C；相关耗时不作性能样本，最终完整门在二者结束后串行启动。混合工作区结果不代替独立提交树和整体审查。

[远程存储集成](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_group_dependency_completion_remote_integration_v1/result.json)无冲突：6项源码变化均属RocksDB及测试，7份本批源码、10运行输入、4参考和原290份工作保持；六目标无需构建，合并后10项定向通过。完整CBO和原DISTINCT/AVG数字保留上文纪元，不冒称合并后全量重跑。
