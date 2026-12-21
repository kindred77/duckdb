# catalog · 版本、快照与租约

按数据库实例管理可用内核版本及保留额度。读者通过租约持有版本，退役后停止发放新租约，仍在使用的产物须保持有效。

## 阅读入口

先读 [KernelCatalog、KernelLease 和 KernelRetention](../../include/duckdb/selfevol/catalog/kernel_catalog.hpp)，再看 [kernel_catalog.cpp](kernel_catalog.cpp) 的版本获取与退役。当前 `RunMaintenance` 和 `AutomaticMaintenance` 也在本文件。

## 职责边界

目录负责版本可见性与所有权。R2 计划将租约与具体调用接口解耦，R7 将选题、验证和发布编排移到 `maintenance`，避免目录直接调用编译和评估。

[返回源码导航](../README.md)
