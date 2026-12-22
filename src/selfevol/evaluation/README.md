# evaluation · 参考、差分与校准

[candidate_evaluation.cpp](candidate_evaluation.cpp) 根据计算族生成独立 KernelArtifact。评估只能访问发布数据契约，不能操作在线目录、版本槽位或租约。

- [kernel_evaluation.cpp](kernel_evaluation.cpp) 按验证语料筛选热点，检查过滤、探测和摘要候选。[set_cost.cpp](set_cost.cpp) 校准集合成本。
- [projection_evaluation.cpp](projection_evaluation.cpp) 评估投影布局和收益。[projection_reference.cpp](projection_reference.cpp) 经 Lowering 核对重建表达式。
- [filter_reference.cpp](filter_reference.cpp) 提供按行的过滤与投影参考语义，支持关闭 LLVM 的构建。

[维护入口](../maintenance/README.md) · [返回源码导航](../README.md)

评估借助内核契约验证稀疏选择、聚合局部状态与排名。直接探测与执行共用 FilterBinding::DirectPredicate，不读取连接的实验开关。
