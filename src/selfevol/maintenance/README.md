# maintenance · 维护编排与复查

[run_maintenance.cpp](run_maintenance.cpp) 实现显式 RunMaintenance。按实例和计算族串行维护，冻结窗口，选取热点，向目录预留槽位，再在目录锁外评估。计入观测、编译、验证和驻留成本后请求发布。维护任务锁不进入逐批调用。

[automatic_maintenance.cpp](automatic_maintenance.cpp) 实现 AutomaticMaintenance。训练、验证和冷却复用同一显式入口。只在调用方提供确定性只读回放时比较原生和候选结果。训练或验证期间的宿主安装与撤销见 [maintenance_binding.cpp](../integration/maintenance_binding.cpp)。

[评估](../evaluation/README.md)负责产生证据，[目录](../catalog/README.md)控制可见性与退役。[返回源码导航](../README.md)

显式回放在 run_maintenance.cpp 中合并和取走独立窗口。自动复查仅决定何时安装与撤销试验，实际连接操作由 integration/maintenance_binding.cpp 实现。
