# S4整体审查与处理

2026-12-09。独立只读审查范围：`29482018f521`至`87a158fec86`；审查未执行测试。
候选实现组合`s4-whole-candidate`为60通过、0跳过；此结果不覆盖审查后修复。

## 阻塞项

1. **Important：扫描批容量漏算目标成本。** `rocks_scan.cpp`重复计算读预算，遗漏include_targets额外成本与隐藏PK列，2048行宽表可被底层合法预算检查拒绝。接受；需统一预算来源，补真实SQL宽表/隐藏PK反例，并审计字符串PK的变长成本。S4保持活跃。
2. **Important：catalog解码分配先于输入边界检查。** `LoadInfo`对记录字节的租约不能限制原生BinaryDeserializer按损坏长度先分配内存。接受；需在通用解码入口分配前检查边界与预算，使用小型安全反例证明，不执行巨量分配实验。

无Critical或Minor。结论为修复后方可通过S4阶段门；不将候选全绿等同阶段完成。

## 范围裁决

- SQL DML、PK约束报告与普通写执行属于S5，继续活跃；不以直接DataChunk fixture声称SQL写入完成。
- DROP物理回收、合并债务、长快照和真实进程崩溃属于S6，继续活跃。
- 多worker及完整性能对照属于S7；当前单worker不宣称并行能力。
- Linux、真实终端及发布包尚未验收，保留独立平台待办。
- 多个独立只读实例和只读文件系统挂载当前不支持，沿用已明确合同。
- 当前ATTACH的catalog_id=1是独立物理域内命名空间，非独立数据库之间的全局唯一身份承诺；表绑定同时持有原生catalog owner。StorageDomain已接受显式CatalogId。未来跨域导出/迁移/FE接入须分配全局逻辑身份或携带域命名空间，不能把局部常量当分布式唯一ID；本轮不建设FE。
- 其他主线的CBO规则和专项不在本次审查施工范围，保留其已有行为。

本阶段整体独立审查已执行一次；后续修复由实施者以反例和相邻回归验证，不重复发起整体审查。

## I1修复证据

共享`ReadMetadataBytesPerRow`是唯一固定成本来源，扫描通过`StorageReadRowCapacity`纳入目标与隐藏PK、最小编码字符串成本及现有max_read_rows上限。变长目标在编码前逐个核算物理行前缀；只有专用StorageReadCapacityException可请求缩小批次，普通损坏/资源/宿主OOM不捕获。同快照重读前失败批完整析构，成功后才推进first，单行放不下明确拒绝。此为本地批处理，不改变无指针的跨节点目标合同，不建设分布式调度。

- `s4-budget-red`：宽表显式PK/隐藏PK两个section均真实SQL失败；`s4-budget-fixed-green`：1测试通过。
- 变长PK初始fixture在累计写事务预算内失败，非有效扫描反例，保留`s4-variable-budget-red`；改为每64行独立提交以隔离写入成本，`s4-variable-budget-red2`真实SELECT失败。
- `s4-variable-budget-green-build`：依赖闭包34步骤，构建成功；`s4-budget-family-green`：35通过、0跳过、19秒，覆盖预算反例、原生SQL过滤、事务及快照。
- 再补完整1024行无重复/遗漏、CBO过滤至末24行与rowid真实PK一致，`s4-budget-unique-cbo-green`：2通过、0跳过、6秒。只有测试增强，未重复35项。

I1当前实现与定向验收完成。I2仍阻塞S4，未做整阶段完成声明；上述预算容量及宿主预留不是RSS硬保证或性能收益测量。
