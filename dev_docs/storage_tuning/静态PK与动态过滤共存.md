# 静态PK与动态过滤共存

2026-12-16，P1/P2进行中。承接[受控组批](PK受控组批.md)的128键IN仍全表供数反例。只优化已有静态有限PK键集与原生可选动态过滤的共存，不把动态值捕获为探针，不改原存储模型/格式、事务/预算/defaults或原T4/T6边界。

既有独立profile显示IN改写为SEMI JOIN，ROCKS_SCAN同时有静态optional IN与动态PRF。GetLookupScan对get.dynamic_filters直接拒绝，成本比较尚未开始。pk_dynamic_isolation_01保持同一最终二进制/32768行READ_ONLY数据，唯一诊断对照关闭join_filter_pushdown：静态IN提示仍在，动态PRF不再生成，立即变为pk_lookup/129probe/1batch、输出128行；默认仍full/32768行。两项完整结果/冻结通过。该设置只用于隔离，不改变产品默认，也不能将删除动态过滤当优化。

检索复用原FrozenSourcePlan/FrozenScanFilters、DynamicTableFilterSet::GetFinalTableFilters及PhysicalTableScan原动态合并时点、TableFilterState/ColumnSegment原生求值。静态有限键集资格与原规划/成本竞争保留；只允许lookup分支接受共存的动态filter set，其他staged源不放宽。静态函数/类型/列/参数/依赖冻结校验保持；动态对象仍由当前原生计划/执行持有，不作为静态键、不序列化运行时指针或复制PRF/Bloom位图，完整JOIN/残余继续。

执行时在原生source global初始化阶段，以已冻结静态过滤为existing_filters，调用当前PhysicalTableScan动态set的同一GetFinalTableFilters合并机制；没有已发布动态过滤时仍走原静态路径。原TableFilterState初始化与SelectNativeRows同时消费完整过滤，不能只解除资格守卫却让bind.native_filters遮掉动态输入。新增控制元数据在原BufferManager权威中有界计费；Native动态payload由原生产者持有，复制的是表达式/小bind数据，共享或借用的位图不重复计费。原输出不借用filter数据，owner只需覆盖当前查询求值。

复用MeasureScanExpression补可选函数bind-data中的隐藏child计量，原只对PK探针临时手工计量的重复逻辑合并到该入口；常量/参数仍按原深度与128MiB控制界限，默认预算不提高。执行前测量现有原生合并输入及静态冻结额度，原控制额度内准入后才复制合并；独立指标报告合并列数及保留控制额度，原Native动态payload不是这份额度或RSS。

验证先旧模式下真实128键IN的RBO工作量RED，再保留默认join过滤下推检查两PK类型、pending/外置Base、完整值/NULL/重复/miss及残余、PREPARE/私有/旧快照与冻结负例/owner/低预算。CBO只检查语义及实际选择，不强选。正常对照沿用原32768行四查询/原生oracle的ABBA（小OR/单键/非PK/128键IN），独立画像确认动态PRF/Bloom仍在且真正减少供数，测量和新源/六模块在F:/db_test_data/storage_tuning_20261213/evidence/pk_dynamic_coexistence_20261216a。无新的提交/维护算法变化，不重跑旧容量/长窗/五状态/474写入矩阵；出现具体反证才扩大对应窗口。P0公平性/更广容量、P1 DML/非主键表条件聚合、缓存A/B及其余P2仍开放。

## 形态诊断

red_01与首轮green_01工作断言均为full，原始失败保留。补独立probe_01（两项完整结果/冻结通过）确认测试另加NULL后，原生IN改写仍为SEMI JOIN，但不再下推任何静态IN提示，只剩动态PRF；这与原无NULL基线不同。新实现对原无NULL基线已经是pk_lookup/129probe/1batch、输入128行，动态合并列1、控制预留981624B；带NULL仍full/32768行，不能从PRF运行时状态反推静态键。故恢复严格工作断言为原无NULL基线，并独立保留带NULL的完整语义对拍；静态提示缺失作为后续原生规划形态问题，不强选、不谎称该形态已优化，也不把首轮失败删去。

原两个带NULL断言不作为本次共存机制的有效RED。另以冻结before_image运行valid_red_01，原无NULL128键查询完整结果128/118/7552正确，随后用现有SQL read_text核对本次真实profile；旧版used_lookup=false/kept_runtime_filter=true，精确违反目标工作断言（SQL exit0、driver预期非零、冻结一致）。candidate_image的同一valid_green_01为true/true，完整结果及冻结通过。未改driver判定或把错误结果当预期。

## 当前验收

green_build_01真实六目标9步/52.879秒，其后owner顺序调整使过滤状态先于其表达式及元数据owner销毁；shape_green_01三项/19秒通过。最终补动态IN的私有长值Delta、旧快照下UPDATE/DELETE/重插，以及仅动态过滤不能生成静态探针的反例，visibility_build_01真实50.227秒重建，visibility_green_01六项/25秒、adjacent_01九项/9秒，均0skip且冻结一致。覆盖两PK类型、pending/外置Base、原生RBO/CBO语义/残余、参数/投影/双tablet/保留输出/取消/低预算，相关预算/Delta/late门保持；不把语义通过当作每个CBO形态都已选lookup。

正常ABBA各侧80行结果/32次计时，完整值与冻结通过。四查询中位Rocks依次2/2/5/7、1/1/4/4、1/1/4/3、1.5/1/4/6ms；Native为1/1/2/3、1/1/4/5、1/1/2/3、1/1/2/3ms。128键目标两个A为7/6ms、两个B为4/3ms；Native B1及Rocks A1共同慢化原样保留，单键/非PK/小OR控制未见同向可归因回退，不凭毫秒精度报固定倍率/尾延迟或产品整体对齐。

独立profile两侧各两项通过且冻结：目标保留SEMI JOIN及optional PRF，输入32768→128行，原64页/2341440B逻辑载荷变为129probe/1batch、2页/73156B；source诊断4.1553→0.5305ms仅作归因，不能替代正常计时。这里是pending Base只读小档，逻辑载荷不是物理盘IO。小OR仍4probe/1batch/2页/73156B；单次source诊断0.3022/0.3536ms反向保留，正常窗口未见持续同向回退，不报该控制的加速。

新增合并控制预留981624B约0.94MiB/活跃目标source（8并发约7.49MiB预留，非RSS），在原128MiB控制上限及同一BufferManager硬预算内；静态路径无该额外预留，Native PRF/Bloom payload保留原生产者权威/使用期，不复制位图。元数据与表达式/求值状态按使用期释放。后续若实际资源或并发回归再针对性补证，不抬额度。源/六模块/完整diff及normal_abba.json/profile_summary.json在F盘专项目录；core C++ OFF、Linux未运行。

当前接受静态有限键集与原生动态过滤的共存，未启用动态值探针或修改成本强选；带NULL的静态提示缺失、其他复合谓词形态、CBO/批量JOIN动态供数及原P0/P1/P2继续，缓存A/B、T4职责与T6延期边界不变。

## 共享主线集成

独立提交86348857a0c后审查并正常合入远端a8e7a5dec28/295947e015e为ea435019302：实现模板以单表达式/provider版本的cursor在未发布状态续行；同阶段root只在同Memo revision/同请求且尚未派发计价时恢复，不发布不完整候选。公共接口变化真实六目标13步/78.564秒重建，cursor_merged_01六项/25秒、0skip及cursor_cli_01二十四项实际RBO/CBO SQL均冻结通过。源/六模块/公共头与完整diff单列integrated_image/integrated.patch，原正常ABBA仍绑定before_image/candidate_image，未重贴集成计时或重复旧容量/长窗。core C++ OFF、Linux未运行，原P0/P1/P2未决保持。
