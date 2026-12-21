# runtime · 执行绑定与回退

宿主通过 [integration](../integration/README.md) 完成绑定。运行时借用[输入视图](../../include/duckdb/selfevol/kernel/input/README.md)，检查当批布局并调用选定的内核，不发布版本或改变物理计划。

| 计算族 | 入口与职责 |
| --- | --- |
| 过滤与计数 | [count_dispatch.cpp](count_dispatch.cpp) 按布局采样，计数只读 CountKernel。[kernel_trial.cpp](kernel_trial.cpp) 管理过滤版本的局部竞争 |
| 扫描 | [scan_selection.cpp](scan_selection.cpp) 保留原始行号，在临时选择向量完成检查后提交。[dictionary_selection.cpp](dictionary_selection.cpp) 处理稀疏字典位置。[scan_decode.cpp](scan_decode.cpp) 管理页解码 |
| 投影与文本 | [projection_experiment.cpp](projection_experiment.cpp) 绑定本批输出。[text_match.cpp](text_match.cpp) 借用字符串向量 |
| 连接 | [JoinProbeBinding](../../include/duckdb/selfevol/runtime/join_probe.hpp) 持有一次绑定，分别借出目录探测与谓词选择接口。[key_encoding.cpp](key_encoding.cpp) 生成批内字典 |
| 归约 | [aggregate_experiment.cpp](aggregate_experiment.cpp) 检查宿主回调并绑定。[aggregate_partial.cpp](aggregate_partial.cpp) 生成局部结果 |
| 分组 | [group_keys.cpp](group_keys.cpp) 准备键和紧凑批次。[group_update.cpp](group_update.cpp) 更新宿主状态 |

## 提交与回退

拒绝执行之前不得写入可见结果。空选择是成功返回零行。扫描的映射入口直接输出原始行号，普通入口按输入选择向量还原行号。两者均拒绝时才由原生执行器处理原批次。

[过滤计数](../../include/duckdb/selfevol/runtime/filtered_counts.hpp) 先检查全部谓词，再按行写入。分组准备失败可回退，CommitGroups 开始写入后只允许成功返回或传播异常，禁止重试。宿主继续负责合并和最终输出。

[返回源码导航](../README.md)
