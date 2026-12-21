# maintenance · 参考验证与成本评估

当前提供原生参考、候选差分、校准和成本估计，供维护流程判断实现是否值得保留。

## 阅读入口

[过滤参考](filter_reference.cpp) 提供对照，[内核评估](kernel_evaluation.cpp) 和 [投影评估](projection_evaluation.cpp) 负责验证与测量，[集合成本](set_cost.cpp) 估算不同表示的代价。当前维护流程从 [KernelCatalog::RunMaintenance](../catalog/kernel_catalog.cpp) 进入。

## 职责边界

评估结果不能自行改变版本可见性。R7 计划把参考与评估移至 `evaluation`，本模块接管发现、编译、验证、发布与复查的编排。维护工作应在逐批执行路径外完成。

[返回源码导航](../README.md)
