# S2 / S3 实施跟踪

2026-12-08；活跃。用户授权继续S2、S3，按[存储计划](storage_plan.md)逐项实施，当前分支原地、小批提交并push。起点57bfa753499；S1三项已完成，不重跑无关full、不启用sanitizer。

## 目标和退出判据

S2实现既定Base v1 writer/reader、真实DataChunk边界、按列范围读取与损坏拒绝、当前平台可靠持久化和私有文件生命周期。S3实现每catalog Delta域、事务私有有界列写集、固定语句overlay、同snapshot的manifest/Delta、同批提交及UNKNOWN收据、冲突/回滚、稳定身份发号与文件pin。具体范围和测试tag以storage_plan.md的S2/S3为准，不用局部codec或DB写入证据代替阶段验收。

S4的SQL注册/catalog/DML不在本次实现范围；S3提供其可直接消费的内部事务状态，不复制SQL表达式/类型系统。FE、分布式运行时仍不施工；逻辑ID/版本/范围保持可序列化。

## 新增前审计与选择

- S1的storage_contracts及Base/Delta精确格式直接复用，新的列值编码器由Base和Delta共同消费。四类型在单一codec注册点映射，非逐查询特判；未支持类型明确拒绝。
- DuckDB Vector::Values和FlatVector::Writer支持当前flat/constant/dictionary边界；不逐cell转旧variant，不为读无条件Flatten。输出先在私有chunk完整构造，全部投影成功后才发布。
- 审计Allocator/BufferAllocator、StandardBufferManager::ReserveMemory及VectorBuffer。BufferAllocator已经把分配/重分配/释放记入宿主池；编码字节和输出向量直接使用它，不再对同一内存ReserveMemory重复计费。目录等元数据的上限与owner另行显式验证，不能把宿主实际分配记账当成所有资源已受限。
- FileSystem/FileHandle已有范围读写、exclusive create、Sync和AbortWrite；LocalFileSystem已有原子MoveFile，但Windows优先SetFileInformation路径不声明目录持久化。RocksDB的WinDirectory::Fsync实际是no-op，不能拿它证明Base文件名持久化。S2必须补通用、明确拒绝缺能力的持久发布合同及测试，不伪造成功。
- 复用现有mbedTLS SHA256和namespaced LZ4；无新crypto/压缩/FS/cache/allocator/test框架。按原生Catch bundle、TestCreatePath及现有runner测试，不迁旧工具/数据。

## 当前状态

- S2进行中：先实现共享列页codec的行为反例与原生向量/内存验证，随后文件读写及持久化。
- S3待S2边界稳定后实施；保持完整目标，不提前标完成。

## 验收记录

原始构建/测试日志保留在本机`.superpowers/sdd/storage_s2_s3/runs/`，小型验收清单在阶段完成时归档到acceptance。当前Windows i9-9900K/D盘SSD，约618GiB可用；独立migration Release build，重型-j8/link2。初始fetch未发现远端新提交，无其他cl/ninja/link进程。
