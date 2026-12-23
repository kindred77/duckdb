# 原生过滤性质的只读片段复用

本切片仅关闭同一 Memo 版本内重复复制性质查询片段的问题。完整 Task 8–10、A5/A6 继续开放。见[验收证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_filter_property_fragments_v1/result.json)。

## 问题与实现

保证谓词、蕴含及 optional-filter 检查对同一表达式和不同输出列反复构建带不透明孩子的原生片段。读路径只检查算子并复制推导结果，不改写片段，但原实现每次都复制其表达式、布局和元数据。

NativeFilterProperties 现在拥有按原始 group 与表达式 ID 索引的片段，只在同一 Memo 版本内复用，版本改变时清空。原始 group 保留别名槽坐标；各个性质对象独立拥有缓存。冷构造和热查询均消耗实际工作额度，失败或不完整的复制不进入缓存。

复用仅限该类内部的性质读路径；原生推导算法、逻辑候选、预算、规则、成本与固定物理构造不变。没有跨版本或全局缓存，也不缓存蕴含查询的真假结果。实际读取的原生只读算法/适配器文件见[源码指纹](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_filter_property_fragments_v1/reference.json)。

## 验证

- 实际 RED：既有性质夹具在16工作单位的局部额度中重复检查弱谓词与强谓词，出现额度异常及错误的弱谓词否定；THROW/STOP_SEARCH 两种模式均保留检查。该 RED 时尚有待完成过滤准备修改，独立最终验收已移开这些文件。
- 同一夹具继续验证原始/换序坐标、组合并、类型拒绝、不同性质对象、异常及局部停止后的完整重试与事实原子发布。
- 独立构建通过；定向规则、Memo、别名、Binding、性质与原 Q16 预算/固定根控制：**ran tests: 54 passed, 0 skipped in 7s**。
- 六份公共 SQL 默认及 warnings、serializer、disabled、projection、bindings 五种配置通过。
- 完整 CBO：**ran tests: 726 passed, 0 skipped in 190s**。原 DISTINCT/AVG 计划门保留，实际结果见证据，不外推失败后未执行语句。
- 20535 项源码、10 项运行输入在验收批内稳定，原有 290 项工作指纹保持。

## 诊断边界与后续

含待完成映射过滤准备的独立诊断中，CopyExpression 的2124次调用消耗109751生成工作；Collect最大深度5，没有深层环迹象。只读复用原型使完整闭包从457897降到371892工作，组/表达式/上下文仍为117/321/80、选定成本仍为164.77211914062499；114条逻辑节点、512条触发、313条候选及416条定价记录逐行一致，见封存的diagnostic/comparison.json；原300000预算仍耗尽。这是工作量诊断，不是实测性能或完整预算门通过证明。

五个待完成文件在发布后恢复；继续处理其余候选准备与调度重复工作，保留合法候选域。全族/规则/入口、产品语义/资源/恢复、固定候选成本测量及干净提交树仍按主计划验收。
