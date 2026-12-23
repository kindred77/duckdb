# PK 批读的原始页定位

2026-12-15。P1/P2 的共同工作量切片，覆盖 LookupColumnsData 按 PK 命中位置定位原 RG 页的步骤。保持 table/tablet/RG/ordinal、持久格式、bitmap、快照、预算与输出顺序；不引入索引或缓存。

## 依据与实现

原实现对每个命中 probe 从 group.pages 起点执行 find_if，寻找包含该 ordinal 的原 PK 页。目录按原 page_ordinal×column_count 排列，所有列的页范围对齐；调用之前，retain_group 已执行完整 ValidateGroup。宽目录和后部页会重复扫描大量无关条目。

已检索 group_descriptor.hpp 的 FindGroupPage（按页号直接定位）、ValidateGroup，以及 ValidateLogicalBase 的 lower_bound。缺少按行位置定位原 PK 页的入口，因此将原循环提取为同一 descriptor 模块的 FindGroupPrimaryPage，先保持线性算法完成基线，再替换为目录上的 lower_bound。首个页保留常数时间快路；返回前仍确认列号与包含范围，不分配额外内存。完整目录校验保持，未用二分查找替代损坏检查。

页终点使用 uint64_t 相加，避免 uint32_t 溢出。目录中的相同行范围跨列连续，lower_bound 返回第一个包含该行的条目，即原 PK 列。未命中仍返回空指针包装，外层保留原错误。旧线性生产循环已删除，无运行时算法开关。

## 取证范围

复用原 Catch bundle、run_storage_check 和 F 盘 proof，新增隐藏局部成本模式。每种目录表示 524288 行，配置为 2/32/128 列×256 页及 32 列×2048 页，每窗口 4096 个 probe；分散与首页两种输入，2 个预热和 8 个正常样本，交错未改的按页号直接定位控制。目录生成、完整校验、逐 probe 页号核验和输出文件写入均在计时窗口外，窗口内结果 checksum 在结束后检查。

这是合成目录上的真实定位函数成本，未生成相应宽表 payload，也没有 IO、SHA、Delta、bitmap 或事务提交时间。两侧各 128 条/8 字段，除耗时外记录逐项相同。

| 目录 | 线性分散定位 ms | 二分分散定位 ms | 线性首页 ms | 二分首页 ms |
| --- | ---: | ---: | ---: | ---: |
| 2列/256页 | 1.19250 | 0.10325 | 0.00520 | 0.00570 |
| 32列/256页 | 19.21455 | 0.11585 | 0.00520 | 0.00610 |
| 128列/256页 | 58.15955 | 0.14160 | 0.00725 | 0.00610 |
| 32列/2048页 | 85.44955 | 0.27815 | 0.00520 | 0.00570 |

首页差异为每 4096 次调用约 -1.15 至 +0.9μs，不能只看相对百分比。按页号控制约 0.053–0.092ms，也有变化，因此不把局部倍率外推完整 API/SQL。除窗口证据外，[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/PK%E9%A1%B5%E5%AE%9A%E4%BD%8D%E6%A3%80%E6%9F%A5%E7%82%B9.json)记录原循环精确条目检查次数与 lower_bound 的源码推导上界，明确区分推导值和实测计数；本次接受的是随目录增长的重复扫描消除，不声明稳定端到端倍率。

## 验证与限制

新边界门和真实 272 行/16 个原始页的批读门在原线性实现上先通过：1/2/17 列、不等长页、每一行及末端/越界，乱序、重复、缺失、NULL 和落 Base 前后结果一致。原实现连同局部窗口 3 项/4 秒通过。

二分候选 11 项/13 秒、0 skip、输入冻结通过，含上述门及既有大页、字符串 PK/Delta、bitmap 只读一次、私有 owner、预算和选行 Base。没有生产缺陷 RED；初次构建的整数收窄错误仅在新测试初始化中，失败结果保留，修正后重新构建通过。

最终格式整理只涉及新增 helper，保留原 descriptor 文件风格，未重排旧代码。最终六目标真实37步/126.617秒重建通过；最终小门4项/3秒、0skip、冻结通过，第二份128条窗口分散定位为0.10145/0.11875/0.14300/0.27945ms，首页0.0057–0.0061ms，输入/checksum保持。operations_01为474条PK/写入代表、21秒、冻结通过。未机械恢复A再次重编：原循环条目数与二分上界及独立两次B窗口已给出一致工作量证据，本切片不靠单次墙钟宣称SQL收益。T4 过滤职责、T6 并行 source 延期及 Base 缓存 A/B 待选保持；其他 P0/P1/P2 和逐关键路径对齐仍未完成。

原始 run：`F:/db_test_data/storage_tuning_20261213/runs/lookup_page_*`；原线性、二分候选及原始源码分别归档于 `evidence/lookup_page_{linear,binary,before}_20261215a`。各耗时绑定该 run 的冻结输入，不冒充后续重链模块。


最终源、六模块、cache与驱动另归档lookup_page_final_20261215a；格式整理前候选窗口保留原冻结身份，不把最终重链模块说成原A/B模块。

共享远端6c9f571777b/8be3d031e05已审查并正常合并：过滤/统计依赖证明保留原输出槽、成员/孩子/CTE读取位置，Memo/性质变化重验，完整证明才发布。公共native_filter_properties.hpp/statistics_provider.hpp闭包六目标真实13步/74.742秒重建通过；lookup_page_merge_green_01为14项/13秒、0skip、冻结通过，覆盖页定位/PK批读/bitmap、CBO实际源/列事实/staged/绑定及SQL多tablet。core C++仍OFF，不冒称远端202项core检查；当前源/六模块/cache及实际CBO改动源归档lookup_page_merged_20261215a，原微窗口及474条代表仍绑定原冻结模块，不重复旧性能窗口。
