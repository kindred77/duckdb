# runtime · 执行绑定与回退

把已选计算实现接到实际批次，适配输入向量、有效位和选择向量，检查调用条件并交付结果。

## 阅读入口

从 [过滤](filter_experiment.cpp)、[投影](projection_experiment.cpp)、[聚合](aggregate_experiment.cpp) 进入。批次试探见 [kernel_trial.cpp](kernel_trial.cpp)，页解码见 [scan_decode.cpp](scan_decode.cpp)。

## 职责边界

仅在没有可见写入且能安全重试时回退。SQL 错误必须传播，状态更新不可重复。投影构图归 [lowering](../lowering/README.md)，参考表达式归 [evaluation](../evaluation/README.md)，批次文本匹配见 [text_match.cpp](text_match.cpp)。R6 按计算族分离绑定和调用，计划选择仍由宿主负责。

[返回源码导航](../README.md)
