# TopKeyFilter 接入边界

## 原生依据与实现选择

- `GroupByTopKey::TryMatch`约束TopN→纯投影链→普通分组聚合，检查键前缀、LIMIT+OFFSET、类型、一致性、可抛错/volatile表达式；`Rewrite`可能物化计算键并附加扫描动态裁剪。
- `PhysicalTopKeyFilter`保留行序，并行共享边界；每次建立global operator state时重置自己的动态过滤状态。上层TopN决定最终组，不能把裁剪器的输出当成精确的前K组。
- 当前动态扫描提示实际可存于`LogicalGet.table_filters`的内部函数bind data，不能只检查`get.dynamic_filters`。`DynamicFilterFunctionData::Copy`共享其数据指针；原生optional包装逐行恒TRUE，只用于统计/存储裁剪，因此旧执行边界不能跟随通用快照进入新计划。
- 采用纯描述、定稿后建立新运行态关联的路线。快照需要保留必需的静态谓词，识别并移除/中性化可证明为optional的旧动态提示；未知的非optional运行态维持明确拒绝。不得全局修改原生FunctionData的Copy语义，也不得丢弃静态谓词。
- 原生匹配/描述与状态建立分开，默认原生路径和CBO复用同一合法性服务。物理选择前不创建可供执行复用的动态边界；冻结模式后构造不能重新挑选关系/聚合算法。若现场需要先以快照隔离修复建立前置条件，仍保留完整配对、动态模式和规则接入任务。


中断交付和后续验收见 [A6 复核](../alignment/a6/scan_filter/source_registry.md#topkey-中断交付复核)。
