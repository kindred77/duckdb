# 原生统计来源登记与失败恢复

第1、2项统计生命周期工作的前置修复，完整第1–6项继续开放。[结果及原始记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_statistics_registration_v1/result.json)。

参考 GPORCA 的组统计所有权与派生职责，CTE producer/consumer 的来源登记不再混入派生统计缓存。Catalog 与 CTE 登记先在临时容器完成全部校验，再发布；Memo 版本只在登记成功后推进。缺少或歧义 producer 的严格拒绝保留，失败后不会因提前推进版本而跳过后续校验。

新增连续重试回归实际 RED：第一次访问拒绝后，其余五处访问未拒绝；修复后该回归与 CTE/固定子统计定向共9项通过、0跳过。统计服务测试为27通过、2项既有生命周期RED失败、0跳过；失败仍是无关插入触发重复元数据派生，以及回滚后ID复用造成旧统计/过期外部帧被接纳。没有将它们关闭。

六运行目标25步一致重建成功，格式及差异检查通过；构建单线程、双CPU亲和性及89°C保护，原290份工作逐字节保留。初始新增夹具错误使用字符串向量而非Identifier向量造成编译失败，修正后才运行行为RED；该编译失败不计生产行为证据。

本提交仅包含登记修复和对应回归；运行工作区还包含两项未提交的生命周期RED回归及既有其他工作，原始日志与工作区三个修改源文件指纹均保留，不能外推为独立提交树验收。统计缓存仍按全局Memo版本清空、登记仍扫描全Memo；组依赖失效、隐式CTE/partition依赖、回滚身份及固定帧来源校验继续按原计划推进。原Q16/DISTINCT/AVG门保持开放，本次未机械重复全量产品门。

远程并发集成：正常无冲突合入截至018b5d5d0fc的存储文档/证据与RocksDB测试变化，六目标预演无需重建，登记及相邻9项再次通过；本切片三项输入指纹与原290份工作保持。见[独立集成记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_statistics_registration_remote_integration_v1/result.json)。
