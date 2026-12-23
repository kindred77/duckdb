# 开发文档

各专项只保留设计、决策、进度、验收结论和复现方法。工具由所属专项维护，原始输出放在仓库外或已忽略的 `build/<专项>/` 下。

- [优化器基线](../scripts/new_optimizer/baseline/)包含采集器、查询定义和建表脚本。按[基线协议](new_optimizer/baseline/protocol.md)指定独立数据库及输出目录。
- [优化器验证](../scripts/new_optimizer/acceptance/artifacts/)包含集合运算、压缩和规划开销探针。压缩验证需要与当前工具版本匹配的外部协议，资源验证接收测量目录。
- [共享验证工具](../scripts/validation/)提供源码与运行时指纹。源码指纹排除文档，包含工具自身。
- [自演进验证](../test/selfevol/)从调用方指定的目录读取原始数据。

历史记录中的旧路径和命令仅说明当时的运行条件。清理前已提交的材料可在 [68e81607674](https://github.com/kindred77/duckdb/tree/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs) 查阅。本地归档不随仓库分发。
