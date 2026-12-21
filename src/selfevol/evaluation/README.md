# evaluation · 参考与差分

[projection_reference.cpp](projection_reference.cpp) 从规范图重建用于差分的原生表达式。单表达式回经 Lowering 核实图身份；多输出由调用方整体核对。拒绝无法还原的图。

这里不管理版本。性能测量、常量和原生结果比对目前仍在 [投影评估](../maintenance/projection_evaluation.cpp)，R7 迁入。

[返回源码导航](../README.md)
