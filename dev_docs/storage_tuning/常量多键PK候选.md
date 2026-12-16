# 常量多键PK候选

2026-12-16，常量键集局部接线通过，P2/P1共同供数方向继续。复用[既有PK候选](PK等值候选接线.md)及默认RBO成本入口，扩展可证明有限常量集合的PK等值析取；不是动态JOIN/PRF接线，也不改变T4、缓存A/B、T6或存储模型。既有SQL画像已证明供数可占批量查询主要成本，但该关联画像不能直接当作本常量集合的收益；本切片补自己的旧实现RED、实际供数与对照。

资格：沿原完整冻结/依赖/类型/副作用/残余过滤守卫，只接受原可索引BIGINT或无collation VARCHAR等值；AND可选择一个有限集合，由原生过滤保留所有残余；OR要求每个分支都能证明有限集合，否则保留普通合法候选。NULL或非法原索引键不能直接当可命中值，无法证明时保守回退。复制/排序去重前复用原表达式计费，冻结集合单独计费；bind相等比较完整类型和值，参数仍随原重绑。

成本：原TableScanWork的index_gets/bytes、两遍页与Delta保守计价按去重键数及全部tablet扩展，保留普通/staged候选和原优化器默认；不在执行器重新择算法。执行复用原LookupColumns及完整返回身份核验、原生残余过滤与输出owner。

资源边界：当前LookupColumns会同时保留整批跨页结果再gather，直接把任意N键塞入单请求会提高原128MiB峰值，可能使逐键合法的查询失败。本切片先沿原单键请求的预算界限流式消费冻结键集，避免引入新容量回退；不宣称已完成多键NativeMultiGet摊销。后续真正组批须基于现有workspace预检和受控前缀决定请求大小，保持旧快照/输出租约及合法低并发进展，不能靠扩大预算或运行时改选扫描实现。该后续仍在P2队列，批量JOIN亦独立开放。

验证：扩展原rocks_scan_pk_lookup夹具，先补两PK类型、RBO/CBO的常量析取/重复/未命中/残余条件与参数门；旧生产先RED，候选再GREEN及冻结/双tablet/private/旧快照/预算/保留输出相邻门。原点查及非PK扫描为对照，性能与计数分列；不重跑P0容量/600秒或完整优化清单。原始源/模块/数据放F:/db_test_data/storage_tuning_20261213/evidence/pk_constant_set_20261216a及独立runs。

## 实现与局部验证

FrozenPrimaryLookup复用原预算与复制/相等机制持有排序去重的Value键集；原单等值也走同一路径。工作估计按去重键数乘全部tablet的index_gets、响应位置字节、两遍Base/Delta页及原生过滤行数，页上界仍是成本估计，不作可见性/预算证明。执行沿原单键LookupColumns循环键/tablet，每次仍完整检查命中位置、PK物理值、投影、原生残余及输出owner，不增加请求内峰值。

原生FilterCombiner会将常量OR转换成可选IN提示（小集合也可能是SelectivityOptional）。规划只从根可选提示的完整静态Native IN子表达式提取常量探针，另计其隐藏bind-data子表达式内存；原提示及外部OR残余仍完整冻结，不把提示提升为“已精确执行”。动态PRF、非静态子项、其他列/类型/副作用仍保守拒绝；未启用T4的PruningOnly/范围职责变更。一般AND/OR/直接静态IN也复用同一有限集合提取，NULL成员不作为命中键；无法证明有限集合则保留原候选。

pk_constant_set_red_01冻结RED为full!=pk_lookup。green_01仍失败，因为首次只识别非selectivity可选包装；修正后optional_01的两类RBO已通过，但CBO仍选择无表过滤的普通Get、OR在外部，原测试强制其选lookup不符合合法候选合同。这两个FAIL均保留，未强改CBO选择。最终contract_01两项17秒/0skip/冻结通过：RBO两PK类型实际仅供2行、3个去重探针含miss；CBO验证相同SQL完整值及原点查，不能宣称其已获得多键加速。直接冻结候选另验去重2键×双tablet=4次index_gets/64B估计、4次实际请求，NULL与8192字节输出在local/global销毁后仍有效。参数重绑/重复/miss、私有更新、非法原索引字符串的保守回退及原旧快照/删除重插/预算门通过。adjacent_01九项12秒/0skip/冻结通过，覆盖work计价、原API多键与字符串/私有/重复、取消和规划绑定/降级。

当前支持默认RBO的此类静态键集资格；CBO回调可接受已具备同样表过滤的Get，但本轮普通SQL的所选计划未体现OR→带表过滤Get。后续须单独区分候选生成、资格与成本选择，不能仅凭最终未选就断言缺了某条Memo规则，也不用接口支持冒充实际选中。CBO该路径、真正受控组批和动态JOIN/PRF均继续留P2。

## 同数据只读正常对照

复用现有SQL replay runner，旧before_image与新contract_image执行ABBA，全部数据/模块/输入冻结。一次创建同一F盘原生PK表与真实TYPE rocksdb表（32768行/BIGINT PK/NULL或64字节VARCHAR），两侧从同一只读数据重开；Rocks为pending Base小档，不外推外置Base、默认并发、冷态或容量。单线程，双方RBO/CBO各2轮预热、8轮正常，依次为多键聚合、单等值控制、非PK length条件聚合，逐结果精确比对。CLI计时仅毫秒粒度，不报微秒级收益。

| 进程中位ms：多键/点查/非PK | A1 | B1 | B2 | A2 |
| --- | --- | --- | --- | --- |
| Rocks RBO | 4/1/4 | 2/1/4 | 2/1/4 | 4/1/4 |
| Native RBO | 1/1/2 | 2/1/4 | 1/1/2 | 1/1/2 |
| Rocks CBO | 97.5/7/7 | 96/7/7 | 97/7/7 | 181.5/13/13 |
| Native CBO | 8/3/4 | 8/3/4 | 8/3/4 | 8/3/4 |

RBO两轮均少约2ms，点查/非PK控制未见可归因回退，并有实际少供数证明；Native B1及Rocks CBO A2漂移完整保留，不猜原因、不宣称CBO稳定收益或整体对齐。原始run为pk_constant_set_sql_{a1,b1,b2_02,a2}，摘要sql_summary.json。

数据setup_01产品exit0，但CHECKPOINT额外输出Success头使runner协议FAIL，原spec/run不改；随后只读四轮完整结果确认实际数据，不重复DDL。首个sql_b2因spec路径拼写错误在启动查询前退出，保留空run；b2_02是该槽第一次实际测量，不是替换失败性能样本。数据身份包含catalog、SST/WAL/manifest、options及原生DB，排除Rocks诊断LOG/LOCK，未把诊断日志当持久数据。没有覆写旧run或重跑ABBA求绿。

## 最终构建与集成

真实六目标构建依次为green_build_01八步23.857秒、optional_build_01六步25.486秒、contract_build_01四步51.628秒。私有rocks_scan_work.hpp签名变化的生产调用方/两个Rocks模块已重编重链；最终归档补此头及原Git blob，不只修生成文件。其后审查并合入fe75e210bc6的统计快照复用：投影及其输入身份/版本仍验证，CreateSnapshot隔离元数据；六目标八步51.744秒，integrated_01四项16秒/0skip、shared_sql_01二十四项实际RBO/CBO重放均冻结通过。后续e99837f5541仅测量文档/产物，不改源码，不重复构建或测试。

原ABBA保持before_image/contract_image身份，集成源/模块单列integrated_image，未拿新模块重贴旧秒数。本机core C++测试OFF、Linux未运行。接受依据为默认RBO真实少供数、语义/预算/owner及正常对照，未宣称所有多键形状、外置Base、CBO、JOIN或整体性能对齐；原P0公平性/容量、非主键表条件聚合、缓存/T4/T6和其余P2继续。

## 最终审查补证

补可选IN外层参数必须是唯一、类型/collation一致的PK列0引用的守卫；只看bind-data中的IN子表达式不足以证明实际输入列。identity_red_build_01因测试使用只读GetChildren接口C2678失败；误启动的identity_red_01用了旧模块，已在run和image内标INVALID_BUILD_IDENTITY，不计通过。改用GetChildrenMutable后有效identity_red_02冻结RED准确暴露误判，再加守卫。另按键vector去重后实际未释放的空槽capacity计费，保留原capture预算上限，不把擦除元素等同释放分配。

final_01为5通过/1失败：原真实TYPE rocksdb的生命周期夹具在DELETE提交时与默认后台维护冲突，返回table write version changed；没有改冲突规则或自动重试。为使private/旧快照/删除重插的逻辑断言可复现，仅该夹具改用既有RegisterTestNativeStorage无维护runtime的压缩后端；产品默认和原真实TYPE只读ABBA保持。双tablet/冻结候选与其他实际TYPE测试仍独立，原默认维护/公平性风险继续保留P0。

最终final_budget_build_01六目标重建后，final_02六项18秒/0skip/冻结通过，含上述有效反例、两PK类型/RBO/CBO语义、双tablet/保留输出、work计价及规划事实/source；最终源/模块在final_budget_image。守卫收紧和空槽计费不改变原ABBA规范输入的请求/值算法，未重复计时求绿。final_image、失败/INVALID及所有原样本保留，不覆盖为最终模块成绩。

独立切片提交dc55ddbc9a3，push遇远端前进后审查并正常合入bbc0b84dc9b/f472250b2ca，合并3a59186cb5e：过滤片段仅在输入绑定不变时复用冻结scalar列表，改变时保留原重映射/检查。公共observer签名实际六目标重建55.833秒；fragment_merged_01四项15秒/0skip、fragment_cli_01二十四项实际SQL均冻结通过，源/模块另存fragment_merged_image。未重复原ABBA/长窗，不把core C++ OFF配置的单元测试当已运行。

再次push遇b07b5f26f00：将原投影的同canonical输入统计复用扩展到FILTER，原provider身份、输入人口/type及无关联条件保持。正常合并88c46678d4f，六目标54.784秒真实构建，statistics_merged_01三项18秒/0skip、statistics_cli_01二十四项实际SQL冻结通过，镜像statistics_merged_image；存储源不变，原ABBA/容量/长窗不重复。
