# 含NULL的IN候选提示

2026-12-16，P1/P2进行中，承接静态PK/动态过滤共存的剩余反例。目标是原生正向过滤IN可使用候选提示，原SQL表达式/JOIN保留三值逻辑；不修改存储设计/格式、事务、默认设置、资源权威或原T4/T6边界。

当前FilterCombiner::TryPushdownInFilter在常量列表见到任意NULL便NO_PUSHDOWN；已冻结真实计划因此只剩动态PRF、没有静态有限键集，仍扫描32768行。非NULL值本身可以描述所有TRUE行的候选超集，但不能替换投影/NOT IN中的NULL结果。复用原TryPushdownInFilter、CreateOptionalExpressionFilter/CreateInExpression与原PARTIALLY保留残余机制：只对正向IN的全部常量列表，有NULL且至少一个非NULL时，以原非NULL常量生成纯可选提示，返回PARTIALLY；不做等值/密集范围全替换，不删除原NULL或原表达式，不对NOT IN、全NULL、非标量或非列探针新增处理。无NULL旧路径保持。

该机制属于原生优化器，Native/Rocks扫描、非PK列条件同族受益；不是storage adapter另建优化器，也不是从运行时PRF生成键。Rocks能否使用候选仍由既有资格/成本比较决定；普通候选和原生动态过滤保持。没有新增精确API用途或跳过UTF8/bitmap/旧快照检查。

验证先新NULL工作断言在旧源码RED，标准sqllogictest覆盖正向/NOT/投影/OR/CASE/全NULL/单非NULL/参数及字符串；补旧IN/TRY/短路/索引和相关原生下推小门。Rocks沿已有两PK类型、pending/外置Base、RBO/CBO、私有/旧快照删除重插/owner/预算门，并要求目标129probe/一批和动态过滤保留。性能用原32768行READ_ONLY数据、原生oracle、无NULL小OR/单键/非PK控制加目标128键含NULL的正常ABBA，独立profile证实提示/源工作/JOIN与运行时过滤，不把带profile时间当收益。源/六模块/所有run在F:/db_test_data/storage_tuning_20261213/evidence/null_in_hint_20261216a。不跑旧容量/长稳/五状态/474写入矩阵；若具体语义/资源/墙钟疑点出现再扩大相应窗口。core C++目前OFF，以实际SLT和产品bundle验收，不声称运行原生C++单元测试。

## 实现与验证

复用常量检查循环记录has_null，仅该分支构造非NULL提示列表，无NULL仍原等值/密集范围/自适应路径，不额外复制原列表。含NULL分支始终纯optional且PARTIALLY，原NULL与残余完整保留；全NULL直接NO_PUSHDOWN。无新设置、结构或编码。

red_build_01真实构建后red_01准确显示含NULL目标full而非pk_lookup（冻结一致），这是工作量RED而非SQL错误。首新SLT使用错误布尔输出/NULL排序夹具，sql_control_01原始FAIL保留；改为显式INTEGER三值输出及ORDER BY NULLS LAST后，旧实现sql_control_02语义门通过。SQL选择器需匹配带sql:绝对名，初次相对路径未选中不计作SLT已跑；随后用可匹配且冻结实际文件的*test/...test模式。

green_build_01及fastpath_build_01六目标成功，最后55.091秒；green_01六项通过、一项在实际SQL执行前因相对include缺失失败，原日志保留。失败项test_hash_join_in_filter_index_scan依赖tpch_setup及require tpch；当前STATICALLY_LINK_EXTENSIONS仅core_functions/json/parquet、无tpch loadable模块，不伪造它通过。已有test_in_filter_index_scan、IN重写与TRY保护通过；新SLT另用32768行range表+真实ART及NULL子查询成员、DELETE/剩余行数补同族集成，adjacent_01六项/4秒、0skip、冻结通过，含易变join过滤保护/IN简化、source计价及批读容量。两PK类型/pending及外置Base/RBO+CBO完整语义与含NULL129probe/一批/动态过滤列1目标均已通过；标准投影三值逻辑及NOT IN未改变。

## 性能与边界

正常ABBA增加无NULL128键作为第四控制，目标为第五条含NULL查询；每侧100行完整结果/40计时、两轮预热/八样本，全部冻结与结果通过。Rocks五查询中位依次1/1/3/3/5、3/2/7/6/6、1/1/4/3/3、1/1/4/3/5ms；Native四轮均1/1/2/3/3ms。B1全部Rocks控制共同慢化，目标也6ms，B2目标3ms而两个A均5ms；反向样本原样保留，尚不声称稳定墙钟收益，不重复同批ABBA求绿。

为归因只补一次保留五查询顺序的独立profile A/B，均完整结果/冻结通过。目标仍有SEMI JOIN与PRF，输入32768→128、64页/2341440B逻辑载荷→129probe/一批/2页/73156B，source单次3.2579→0.3833ms；新增控制预留981624B与前切片无NULL目标相同，非RSS。五条中前三控制读取工作量相同、无NULL第四控制仍129probe/一批/2页；独立source与规划未复现B1共同慢化，但该证据不能追溯解释B1，也不替换正常样本。正常B1原因未归明，当前接受依据为完整语义/资源门、可复现少供数及控制中未发现候选专属持续回退，保留墙钟限制。数据是pending Base只读小档，逻辑载荷不冒充物理IO或整体对齐；core C++ OFF、Linux未运行。

继续更广复合/参数形态、CBO及批量JOIN/动态供数；P0公平性/容量、P1 DML/非主键表条件聚合和缓存/T4/T6边界保持。新hint同族也适用于原生及非PK列条件，未增加Rocks无主键表后端，不能把本项当作该关键路径已完成。

## 主线集成

独立提交3dbca3b5c61后审查并正常合入远端3f844756b69为9c09d747def：计价/frontier游标与CTE生产者依赖在同版本阶段停点续行，新子任务先预留完整依赖工作再发布，不改存储预算或源接口。公共调度头真实六目标13步/86.668秒重建，pricing_merged_01六项/25秒、0skip及pricing_cli_01二十四项实际RBO/CBO SQL均冻结通过。源/六模块及新增调度头/源单列integrated_image/integrated.patch，原ABBA仍绑定before_image/candidate_image，不重贴集成秒数或重复旧容量/长窗。core C++ OFF、Linux未运行，正常B1未归因及原P0/P1/P2未决保持。
