# 构建现场与路径附录

2026-12-08；当前规范附录。执行以[通用规范](AGENTS.md)、当前源码/CMake为准，历史目录不是可用构建证据。

## 探测和当前样例

Windows核对Get-CimInstance Win32_Processor、Get-Partition -DriveLetter实际卷后Get-Disk、Get-Volume，结合Get-PhysicalDisk与用户已确认介质。Linux核对lscpu及lsblk -d -o NAME,ROTA,MODEL。源码/build/数据卷分别判断，不因盘符/OS沿用另一环境。

当前i9-9900K、D盘HP SSD EX920 NVMe，源码D:/mywork/projects/cpp/duckdb。旧E/F的HDD工作负载结论不能套用当前D盘。VS2022 Community在D:/software/vs2022/2022/Community；cmake位于其Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin；Ninja/Python在E:/software/msys64/ucrt64/bin。仅为此机事实，换机重新发现，产品CMake不写绝对路径。

## 构建纪律

- 代理自行执行、等待并验证；先核对HEAD/工作区/他人进程、配置/源码目录、编译器/标准/CRT、符号和目标，不重配另一主线build。
- 重型默认-j8，链接并发保守限制，不叠加第二构建。Core Ultra 5 125H已知慢编现场全部编译上限-j2；不能因Windows+SSD套此例外。
- Linux i9-10850K+SSD有散热风险：重型前sensors查package/core，约90°C警戒不启动新任务；短时越线观察，持续高温/上升/不稳则中断；重型-j4上限，降温低频分段查，不忙轮询。其他机器先确认条件。
- Windows Release避免无必要的大PDB/link map；当前仓库没有旧YIHUDB_RELEASE_DEBUG_INFO开关，应查实际CMAKE_BUILD_TYPE/编译链接flags。确需符号化一次决定范围并记录，不反复切换重编。
- 核心默认C++17；span/stop_token相关新目标使用目标级C++20，沿真实头依赖传播。MSVC默认静态CRT；跨模块STL/异常/所有权对象统一，不链接旧/MD库后假称兼容。
- 先加载实际VS vcvarsall x64再configure/build；Ninja版本按配置固定。新增源登记实际CMake清单，扩展/测试用本仓库机制，不搬旧分级函数/静态glibc配置。
- build/数据/大日志放有空间的工作盘；长任务保留句柄、估算窗口、分段低频轮询，接近完成/状态变化/资源异常再加密；超时不重启，状态文件不替代实际进程核对。

## 当前测试机制

先用`cmake --build <build> --target help`核对目标。当前分支shell+test extension+duckdb_add_test_bundle生成测试bundle，test/CMakeLists生成test/unittest.py/.bat包装器，使用scripts/ci/run_tests.py；不假定旧unittest.exe仍在。

```text
cmake --build <build> --target <实际shell/扩展/bundle目标> -j8
python <build>/test/unittest.py --list-tests "<精确tag或SQL文件>"
python <build>/test/unittest.py "<精确tag或SQL文件>" --workers 1
```

上述是参数模板，不是已执行证据；先list发现范围，再读真实退出码/内容。完整回归按full纪律另论证，Linux代理sanitizer须明确批准。未建目标/开关不虚构可运行命令；实际配置/验收记录在专项，本附录不复述任务PASS数量。
