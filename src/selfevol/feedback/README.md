# feedback · 执行观测与热点线索

在预算内采集批次行数、可用布局、命中和耗时，将线程局部观测合并到窗口。保留无法构图或没有可用计时的原因。

## 阅读入口

从 [过滤观测](filter_observation.cpp) 或 [投影观测](projection_observation.cpp) 的 `Create`、`Record`、`Finalize` 跟踪采集。投影的 `ProjectionWindow::HottestNative` 按合格耗时选题，过滤机会与净收益估计见 [opportunity.cpp](opportunity.cpp)。

## 职责边界

热点只说明值得调查，不能直接触发发布。R4 计划将资格、排序和收益预测迁到 `discovery`，此处保留采样、归并及只读窗口。

[返回源码导航](../README.md)
