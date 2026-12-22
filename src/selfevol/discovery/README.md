# discovery · 从窗口发现优化机会

从 [反馈模块](../feedback/README.md) 获取已完成的窗口。有两类决策，分别服务于维护选题和诊断分析。

| 问题 | 入口 | 输出 |
|---|---|---|
| 已有实现中，哪一个最值得先验证 | [NativeHotspots::Rank](native_hotspots.cpp) | 原生合格耗时最大的条目及各类原因数量 |
| 哪些过滤模式需要补测、扩展或复查 | [OpportunityDiscovery::Rank](opportunity.cpp) | 工作量排序、建议动作和具备充分证据的净收益排序 |

## 原生热点的判定

过滤和投影共享同一条基本规则。排除已使用专用版本的条目，至少有两次完成的执行，且测得合格耗时。按 eligible_ns 降序选第一名，同分保留原窗口顺序。投影需有完整的图且有校准路径，排除截断和通用 REGION。过滤维护可通过只读谓词限定验证语料和选择率，避免不具备验证条件的热点遮蔽合法候选。

每个条目只计入一个原因。ELIGIBLE 包含入选者和合格但耗时更低者。选择结果借用原窗口，归并、移动或释放之前使用。容量溢出和未计时行不作为实测耗时外推。执行、编译、发布均由其他模块负责。

## 调用链

1. [PhysicalProjection](../../execution/operator/projection/physical_projection.cpp) 或 [PhysicalFilter](../../execution/operator/filter/physical_filter.cpp) 记录完成的工作。
2. [KernelCatalog::RunMaintenance](../maintenance/run_maintenance.cpp) 取出窗口，通过 [维护适配](../evaluation/kernel_evaluation.cpp) 进入 NativeHotspots。
3. 选题后另行验证类型、布局、成本和资源。未通过时保留原生路径。

[冻结窗口用例](../../../test/selfevol/opportunity.cpp) · [返回源码导航](../README.md)
