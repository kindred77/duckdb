# Memo 归并索引微测

Linux reldebug。A 为 768a751d361，B 在此基础上修改 memo.cpp。单进程串行运行，同一探针，
两核亲和性，监测 CPU 温度。固定输入由 probe.cpp 构造。每轮新建 Memo，在同一组登记
N 个表号不同但都输出整数 42 的投影，再并入一个独立等价投影。仅计 MergeGroups 的
steady_clock 纳秒，创建、验证及输出均在计时外。运行前后核对组成员数和代表组。

- before.tsv 是定位阶段的旧库样本，不参与 ABBA。
- 依次运行 a1、b1、b2、a2。各宽度剔除 repeat=0，每侧合并两轮共 22 个样本取中位数。
- 128 的两次 A 中位数分别为 357103 和 59295 ns，波动大，不据此推断收益。
- 1024 的 A/B 中位数为 542217.5 / 382170 ns。4096 为 3170470.5 / 1661830.5 ns。
- 样本只覆盖大组吸收单个新成员。未测大量重复成员删除、查询总耗时、峰值内存或并发收益。

从仓库根目录编译，分别以 LD_LIBRARY_PATH 指向已冻结的两版 libduckdb.so 后运行。
在已有的单任务温控环境内按顺序执行，输出写到新的实验目录。

```bash
c++ -O1 -g0 -DNDEBUG -std=c++17 -Wl,-rpath,"$PWD/build/reldebug/src" -Isrc/include -Ithird_party/fmt/include -Ithird_party/utf8proc/include -Ithird_party/hyperloglog -Ithird_party/skiplist -Ithird_party/concurrentqueue dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_memo_merge_index_v1/probe.cpp -L build/reldebug/src -lduckdb -o /tmp/memo_index_probe
```

SHA-256 如下。

| 文件 | 摘要 |
|---|---|
| probe.cpp | 3a5081d4a2e250baa1552f6b698b8afb96b7ba071c76e81a70b2418b035a3c56 |
| 探针二进制 | ee87171da027c818b8a6f77fe3285a592d6ba8c04b802ff58fc8ea7268da05dd |
| A memo.cpp | 9790279c574303ba0cfa33a9cd5f8bfb690310baaec595dcb6498ff7389b5732 |
| B memo.cpp | 8a5d15bca351b7e014adc4ae1b01cab879cc9c6a5b2d3c6ad47f1788a8593928 |
| A libduckdb.so | 8924ceb7457380a062a3fd9710adc29010b80d0e5dd827f85eb226b305e771d8 |
| B libduckdb.so | 9facec038b1943c78f9b57c9a8c6663d8ffa3182cc2b06e59db98fd09f226d97 |
