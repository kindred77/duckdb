# CostContext 已有固定统计对的身份复验

状态：本切片已实现并通过所列验证，第1–6项整体仍开放。[结果及原始材料](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_reused_statistics_identity_v1/result.json)。

GPORCA CCostContext 的统计归属其组和优化上下文；DuckDB适配显式携带查询、事务、参数、Memo版本及组身份。此前复用分支只核对请求键与提供者版本，并检查帧的组依赖仍有效，遗漏帧自身版本/组与请求键的一致性。两侧current/baseline分别覆盖session、transaction、query、parameters、memo及另一有效组，原代码12处均未拒绝。

复用前补齐帧版本和请求组校验，保留既有组实例/额外来源验证和不完整对拒绝；不清空缓存、不重绑定、不替换固定帧。回归同时恢复原帧再次复用，核对指针及10/100的current/baseline保持。

验证安排：单线程/双CPU亲和性一致重建六运行目标，随后身份负向/合法复用及完整统计定向，再完整CBO。复用分支被全部算子族和阶段消费，定向不能证明所有既有候选消费者仍满足身份合同，因此需要一次稳定源码的完整CBO门。该修复不改合法计划、预算、模型或统计算法，不机械重复原SQL/config全量；原Q16/DISTINCT/AVG及失败后未执行语句继续开放。原290份工作保留，测试worker1/maxthreads2/retry0，89°C保护，无sanitizer。

最终48项定向通过，覆盖12组非法身份拒绝、恢复原帧后正常复用及完整统计合同；完整CBO765通过/1个原Q16失败/0跳过、170秒。原Q16预算300000和两种剪枝断言保持；原DISTINCT第431行、AVG第38行及未运行后缀继续开放，本切片未重复对应SQL门。20537源码、10运行文件及3份参考在验证期间一致，原290份工作逐字节保留。格式及源码差异检查通过，混合工作区不代替独立提交树门。

远程并发集成：正常无冲突合入截至d6e63cf521b的9个存储文档/证据/测试文件，3项源码差异均为RocksDB测试；未重叠本切片或原290份工作。六目标预演无需重建，2项实现输入、10运行文件及3份参考未变；合并后13项定向通过。完整765/1数字保留原纪元，见[集成记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_reused_statistics_identity_remote_integration_v1/result.json)。
