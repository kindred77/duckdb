# InkFuse 实验证据与复现

[返回专项入口](README.md) · 2026-12-17 · 证据仅适用于独立原型

## 代码里程碑

| 固定提交 | 验证内容 |
|---|---|
| [e7bca3a](https://github.com/kindred77/inkfuse/commit/e7bca3a) | MinGW64 原生 Windows 构建，GCC 生成 DLL，Windows Job Object 管理编译任务，运行器与 DLL 共享 FragmentCache |
| [d884c96](https://github.com/kindred77/inkfuse/commit/d884c96) | ORC 最小程序经状态指针把 40 改为 42，回调真实 hash8，Q6 的两个 Pipeline 通过 LLVM 执行 |
| [a2d3703](https://github.com/kindred77/inkfuse/commit/a2d3703) | 扩展运行时符号、指针、类型转换和 Join，使用 LLVM O2，完成四条查询对比 |
| [403c41c](https://github.com/kindred77/inkfuse/commit/403c41c) | 导出 COFF 对象、反汇编、条件计数变换和行序对照 |
| [b723fd7](https://github.com/kindred77/inkfuse/commit/b723fd7) | 同一模块生成双入口，按实际输入块在线竞争，覆盖短输入与双工作线程 |

原型由 C++ 构造物理计划。沿 [Q6](https://github.com/kindred77/inkfuse/blob/403c41c/src/common/TPCH.cpp) 进入 decay，形成由带类型的 IU 传递数据依赖的子算子图。CompilationContext 生成 IR::Program。[BackendLLVM](https://github.com/kindred77/inkfuse/blob/403c41c/src/codegen/backend_llvm/BackendLLVM.cpp) 转换表达式、控制流和运行时调用，验证模块，经 O2 优化后交给 LLJIT。每条 Pipeline 独立查找 `uint8_t execute(void **)`。该接口是实验 ABI。

## 第一组实验：编译准备和执行分别计时

Intel Core Ultra 5 125H，Windows x64 Release，单工作线程。MinGW GCC 15.2 使用 -O2 -march=native，LLVM 21.1.8 使用默认 O2 Pass 流程与 LLJIT。lineitem 样例 6,005 行重复 512 次得到 3,074,560 行，其他表不变。含重复键和重复模式，无标准 TPC-H 规模含义。

每条查询每后端预热一次，随后按 GCC、LLVM、LLVM、GCC 顺序运行三轮。每次重新编译，下表是每项六次正式测量的中位数，单位为毫秒。[56 次原始记录](https://github.com/kindred77/inkfuse/blob/403c41c/experiments/orc/measure.csv)

| 查询 | GCC 准备 | LLVM 准备 | GCC 执行 | LLVM 执行 |
|---|---:|---:|---:|---:|
| Q1 分组聚合 | 1951.059 | 26.664 | 53.585 | 51.170 |
| Q3 连接 | 3630.728 | 40.878 | 26.972 | 23.300 |
| Q5 多表连接 | 5422.746 | 60.989 | 36.727 | 34.097 |
| Q6 过滤与求和 | 1715.981 | 17.017 | 12.388 | 23.157 |

- 测试模式串行准备全部 Pipeline。准备包含执行器准备、转换、编译、链接和符号查找，GCC 包含进程和文件成本。LLVM 准备耗时约为 GCC 的 1/73 至 1/101。该比例不能推广到纯编译器 CPU 开销或默认并行启动延迟。
- 执行包含状态设置、工作线程、运行时任务和少量输出。排除进程启动、GCC 生成 Fragment、加载数据、计划构造和最终清理。56 次结果经行数和排序后容差检查一致。Q1、Q5 波动较大。
- 单看第一组 Q6，若只编译一次、缓存完全命中且执行成本稳定，约 158 次复用后 GCC 累计时间可更低。这个推算未包含缓存管理，也没有实现跨查询缓存。下一组说明进一步优化会改变这个交点。

## 第二组实验：只改变条件合并策略与输入行序

[反汇编](https://github.com/kindred77/inkfuse/tree/403c41c/experiments/orc) 观察到 GCC 使用两处过滤跳转和标量 FMA，LLVM 默认四处过滤跳转及分离的标量乘加。两边核心循环均未观察到多行 SIMD。Count 在 O2 后将已求值的多个 i1 合取项零扩展求和，再比较是否全部为真，降至一处过滤跳转。循环控制跳转不计入。仅处理已有布尔值，不提前求值可能抛错的表达式。

每个输入一个进程，每版本预热一次，正式测试覆盖三种模式的六种排列。共 42 次运行，显示精度下收入均为 39910358.3232039。下表为执行中位数，单位为毫秒。与上一组分轮测量，不跨组计算加速比。

| 行序及原始记录 | GCC | LLVM 默认 | LLVM Count |
|---|---:|---:|---:|
| [原始排列](https://github.com/kindred77/inkfuse/blob/403c41c/experiments/orc/q6-original.csv) | 15.062 | 26.740 | 13.489 |
| [按过滤结果分组](https://github.com/kindred77/inkfuse/blob/403c41c/experiments/orc/q6-grouped.csv) | 8.637 | 5.054 | 8.779 |

每块数量条件通过 2,781 行，最终命中 116 行。稳定排序保留命中行的相对次序，数量条件真假切换次数按首尾相连计算从 3,008 降到 2。排序耗时排除。原排列 Count 吞吐约为默认的 1.98 倍，分组排列默认吞吐约为 Count 的 1.74 倍。

**可据此保留两个候选。** 提前退出能减少读列，合并跳转可能减轻不可预测分支的代价。尚未采集硬件计数器，无法分离分支误预测、指令调度、内存访问及 FMA 差异。切换率只作为特征。差分一致也无法证明所有浮点输入逐位等价。

## 第三组实验：同一查询在执行中选定 LLVM 版本

在 [b723fd7](https://github.com/kindred77/inkfuse/tree/b723fd7/experiments/orc) 上，[编译器](https://github.com/kindred77/inkfuse/blob/b723fd7/src/codegen/backend_llvm/BackendLLVM.cpp) 在 O2 后克隆入口。只有合取变换确实生效才保留第二份函数。两者共享 ORC 模块、取块游标和算子状态。[CompiledRunner](https://github.com/kindred77/inkfuse/blob/b723fd7/src/exec/runners/CompiledRunner.cpp) 按工作线程分别决策。每个非空块只运行一次，结果直接进入聚合。各预热一块，再以 AB、BA 交替测八对块，按内核耗时除以输入行数的中位数排名，平局选默认。余下块不计时、不复测。6,005 块中前 18 块占 0.30%，其中 16 块计时。

[原始 48 条记录](https://github.com/kindred77/inkfuse/blob/b723fd7/experiments/orc/adaptive.csv)中，两种大输入各 22 条，另有小输入 4 条。下表为每个大输入、每种模式各预热一次后，六种运行顺序的单工作线程中位数，单位 ms。合计取每轮准备加执行后再求中位数。执行包含自适应日志，合计不含启动、装载、物理计划构造和清理。

| 行序 | 策略 | 准备 | 执行 | 合计 | 选择 |
|---|---|---:|---:|---:|---|
| 原始 | 默认 | 21.647 | 30.993 | 53.076 | 固定 |
| 原始 | Count | 21.150 | 12.900 | 34.882 | 固定 |
| 原始 | 自适应 | 26.226 | 13.208 | 39.937 | 6/6 Count |
| 分组 | 默认 | 21.209 | 6.578 | 27.755 | 固定 |
| 分组 | Count | 21.135 | 11.520 | 32.325 | 固定 |
| 分组 | 自适应 | 26.786 | 7.372 | 33.356 | 6/6 默认 |

- 原始排列自适应相对默认节约约 13.14 ms 合计时间，分组排列反而多用约 5.60 ms。**两组均选中了固定版中位数更快的一方，两组合计时间均慢于事先知道最佳版本的固定方案。** 应分别评估是否值得生成、是否值得采样及哪种实现更快。不能把执行差值全部归于采样。
- 两组各做一次双工作线程检查，各线程选择与对应单线程一致。小输入 6,005 行共 12 块，报告样本不足。自适应累计行数与输入相符，48 次收入相对各自基线通过 1e-10 容差检查。行数与标量结果不足以证明每个行号恰好处理一次，YihuDB 需比对完整选择序列。
- 测的是重复模式下的前缀采样。没有验证负载漂移、并发噪声、跨查询复用和原生向量化比较。两个版本处理不同数据块，分布偏斜可能改变排名。18 块、512 行和 O2 后改写均只属于此次实验。

## 复现

在独立 InkFuse 仓库按[固定版本 README](https://github.com/kindred77/inkfuse/blob/403c41c/README.md) 配置 LLVM 21 和 MinGW64。以下命令在其仓库根目录执行。先确认关闭额外的转储和条件实验开关，测量期间不要并行构建。

```powershell
ctest --test-dir build-win --output-on-failure
python experiments/orc/compare.py 512 3
python experiments/orc/q6_data.py
python experiments/orc/predicates.py repeat
Copy-Item build-win/predicate.csv build-win/result-original.csv
python experiments/orc/predicates.py by_filter
Copy-Item build-win/predicate.csv build-win/result-grouped.csv
python experiments/orc/disassemble.py
```

以上固定版本用于前两组。第三组使用独立仓库提交 `b723fd7` 对应的构建与数据，运行 `python experiments/orc/q6_data.py` 后执行 [adaptive.py](https://github.com/kindred77/inkfuse/blob/b723fd7/experiments/orc/adaptive.py)，检查 `build-win/adaptive.csv` 和 stderr 的 ADAPT 记录。单次观察可用 `INKFUSE_BENCH=1` 下的 `predicates adaptive` 与 `run q6 mode LLVM`。

保存每轮 CSV、环境和源码版本。反汇编单独运行，避免文件输出污染计时。原型保留 GCC Fragment 启动路径，LLVM 仍缺完整 IR 覆盖、LLVM Hybrid、异步取消及长期缓存。Windows 结果不代表 Linux 验收。
