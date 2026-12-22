# feedback · 执行观测与热点线索

在预算内采集批次行数、可用布局、命中和耗时，将线程局部观测合并到窗口。保留无法构图或没有可用计时的原因。

## 阅读入口

从 [过滤观测](filter_observation.cpp) 或 [投影观测](projection_observation.cpp) 的 `Create`、`Record`、`Finalize` 跟踪采集。窗口由 Take 移交给调用方。排序与净收益估计见 [discovery](../discovery/README.md)。

## 职责边界

这里只负责采样、归并和有界保留。达到容量时的淘汰或溢出属于观测预算控制，不能据此判定候选有收益。

[返回源码导航](../README.md)

WorkloadProfile 负责有界画像合并。对外交换图与计数时使用 program/work_sample.hpp，目录无需读取观测窗口。
