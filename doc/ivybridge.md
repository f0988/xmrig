# XMRig-IvyBridge 适配说明

适用目标：Intel Core i5-3570（Ivy Bridge，4C/4T，6 MB L3）、Intel B75、16 GB DDR3-1600 双通道、Ubuntu 26.04 x86_64。

## 1. 结论

Ivy Bridge 的指令集组合是 SSE2、SSSE3、SSE4.1、SSE4.2、AES-NI、AVX、POPCNT，**没有 AVX2、VAES、BMI2、AVX-512**。上游 XMRig 已经具备按运行时 CPUID 选择实现的能力，因此本项目不复制一套指令集实现，也不把不存在的硬件能力伪装出来。

本轮修改集中在硬件能力检测的健壮性、构建期 CPU 调优入口和 Intel GPU 的通用 OpenCL 路径：

- CPUID 特性检测先检查基本/扩展最大叶，避免在不支持叶 7、叶 0x10 或扩展品牌字符串的 CPU 上读取到无关数据。
- VAES 能力同时要求 AVX2；这与仓库中 256 位 VAES 实现的实际编译要求一致。
- 新增可选 `XMRIG_TUNE`，只传递 `-mtune=<value>`，不启用新的 ISA 扩展。默认保持通用基线。
- 无 hwloc 时通过 CPUID 叶 4 读取共享 L3 大小，使 RandomX 与主算法 CryptoNight 的自动线程数与缓存容量相关，而不是简单取逻辑处理器数的一半。
- OpenCL 后端默认启用平台自动选择，并在平台厂商是 Mesa 等中间层时按设备厂商匹配；找不到实际 GPU 设备时不会创建软件模拟设备。
- RandomX OpenCL 生成器会检查 `CL_DEVICE_MAX_MEM_ALLOC_SIZE`，避免共享内存 Intel iGPU 上分配完整数据集或每线程缓冲区失败；Intel 设备走通用 VM runner，不使用 AMD GCN JIT 二进制。
- 非 AMD 设备由 worker 把一个 OpenCL 线程配置拆成 1–4 条独立命令队列（lane），让一条队列等待结果时其他队列继续提交计算；RX 每个 lane 的 intensity 必须保持 64 的整数倍，避免违反内核的 `reqd_work_group_size(64)` 约束。
- RandomX 的 GPU 数据集上传改为同一设备只上传一次，按 seed 缓存；多 lane 不再重复复制同一份 2.18 GB 数据集。
- CPU worker 的 `sched_yield` 改为按 1 ms 时间间隔触发，减少系统调用但不放弃对 GPU 主机线程的让出。

没有改动 RandomX 的 JIT 算法或 AES-NI 汇编实现；这些路径在 Ivy Bridge 上已经由现有运行时检测选中正确的分支。

## 2. 目标平台计算边界

| 能力 | i5-3570 | XMRig 中的使用方式 |
| --- | --- | --- |
| AES-NI | 有 | CryptoNight/ASM 与 RandomX 硬件 AES 路径 |
| SSE4.1 | 有 | CryptoNight 与 Blake2 的 SSE4.1 路径 |
| AVX | 有 | RandomX JIT 中需要 AVX 的代码路径 |
| AVX2 | 无 | Blake2 AVX2 与 RandomX AVX2 数据集初始化的编译产物不会在运行时选中 |
| VAES | 无 | CryptoNight VAES 路径不选中 |
| BMI2 | 无 | 不启用相关优化 |
| AVX-512 | 无 | 不启用 AVX-512/RandomX VAES-512 路径 |

RandomX 线程自动配置依赖 hwloc 提供的拓扑。按当前公式，i5-3570 的 6 MB L3 与每线程 2 MB scratchpad 会得到 3 个并发 RandomX 线程；实际是否优于 4 线程需要通过目标机器基准测试确认，不应仅凭核心数假设。

未启用 hwloc 时，`BasicCpuInfo` 会用 CPUID 叶 4 查询 L3；目标机的 6 MB L3 会得到 3 个 RandomX 线程；对于同样使用 2 MB scratchpad 的主算法 CryptoNight 也会按同一容量公式回退。CPUID 查询失败时保留原来的保守回退行为。

### Intel HD Graphics 2500

HD 2500 属于 Ivy Bridge 的 Gen7 图形核心。Linux `i915` 内核驱动负责显示、电源和视频加速，它本身不是 OpenCL 计算运行时。要使用 GPU，目标系统还必须安装一个真正暴露该设备的 OpenCL 实现；XMRig 只通过动态加载的 OpenCL 库调用它，不伪造平台或设备。

上游默认把 OpenCL 平台固定为 AMD，导致 iGPU 不会被自动发现。本仓库现在默认使用 `"platform": "auto"`：先匹配平台名称/厂商，再按设备厂商匹配，最后选择第一个实际带有 GPU 设备的平台。配置中显式写 `"AMD"`、`"INTEL"`、`"NVIDIA"` 或平台下标仍然有效。Intel 设备不会进入 AMD GCN JIT 路径，而是使用通用的 `OclRxVmRunner` / 通用 CryptoNight OpenCL 内核。

实际可用性受运行时限制，不能仅凭 `i915` 或 `OpenGL` 推断：

- `Beignet` 曾经提供 Ivy Bridge 的 OpenCL 支持，但已停止维护，并从 Debian 12 / Ubuntu 22.04 起移除；Ubuntu 26.04 默认源通常不再提供。
- Intel NEO Compute Runtime 不支持 Gen7 Ivy Bridge。
- Mesa Rusticl 是否可用取决于发行版 Mesa 是否启用 `crocus` 驱动。若系统提供该路径，可尝试 `RUSTICL_ENABLE=crocus`；能否成功必须以 `clinfo -l` 和实际启动日志为准。
- 若没有可用的 OpenCL 运行时或 `clinfo -l` 看不到 HD 2500，XMRig 会禁用 OpenCL 后端并继续使用 CPU，不会以 CPU 实现、软件模拟或虚假设备枚举冒充 GPU。

RandomX 还需要为数据集创建约 2.18 GB 的 OpenCL 缓冲区，并额外分配每线程的 scratchpad/VM 状态。生成器现在把 `CL_DEVICE_MAX_MEM_ALLOC_SIZE` 纳入判断；无法容纳完整数据集的设备不会生成 RandomX OpenCL 线程。CryptoNight 系列所需的 GPU 缓冲区较小，但同样取决于驱动报告的最大分配大小和共享内存余量。

## 3. 修改文件

### `src/backend/cpu/platform/BasicCpuInfo.cpp`

- 增加 `max_cpuid_leaf()`，缓存 CPUID 叶 0 与叶 0x80000000 返回的最大叶号。
- `has_feature()` 在查询基本叶或扩展叶前检查叶号是否受支持。
- 品牌字符串读取改为检查扩展叶 `0x80000004`，而不是错误地检查基本叶号是否大于等于 4。
- `has_vaes()` 要求 `has_avx2()`；Ivy Bridge 上结果仍为 false，不改变原有正确结果，但避免在假设性的“有 VAES 无 AVX2”CPU 上选中 256 位 VAES 代码。
- 新增 CPUID 叶 4 的 L3 查询；`threads()` 在 hwloc 不可用且 L3 已知时按 `(L3 + scratchpad / 2) / scratchpad` 选择 RandomX 与主算法 CryptoNight 线程数，结果仍受逻辑处理器数限制。

### `src/backend/cpu/CpuWorker.cpp`、`CpuWorker.h`

- 保留 `yield` 配置和默认启用，但不再每次 hash 都调用 `sched_yield`；改为距离上次让出至少 1 ms 才调用一次。这样 CPU 挖矿线程仍会周期性把执行机会交给同核上的 OpenCL 主机线程，同时减少高频小哈希场景下的系统调用。

### `cmake/flags.cmake`、`CMakeLists.txt`

新增 `XMRIG_TUNE` 缓存变量。仅当使用 GCC/Clang 且目标为 x86_64 时添加 `-mtune=${XMRIG_TUNE}`；其他编译器或架构只给出配置警告并忽略。`-mtune` 不改变可用指令集，不违反“避免无条件启用新指令集”的约束。

### `src/backend/opencl/OclConfig.cpp`、`OclConfig.h`

- 默认启用 OpenCL，并新增 `"platform": "auto"` 语义；未显式配置平台时遍历平台并选择第一个有 GPU 设备的平台。
- 当平台厂商是 Mesa 等中间层时，按平台名称/厂商和设备厂商共同匹配 `"AMD"`、`"INTEL"`、`"NVIDIA"`，保留原有显式平台下标行为。

### `src/backend/opencl/generators/ocl_generic_rx_generator.cpp`、`ocl_generic_cn_generator.cpp`

- RX 生成器检查最大单次分配大小，把数据集和每个 runner 的缓冲区纳入容量计算，并在无法创建数据集缓冲区时跳过 OpenCL RX 线程。
- CN 生成器在被报告的空闲内存小于保留余量时返回 0，避免无符号下溢。
- Intel RX 的 intensity 系数提升到 32，但仍受 `CL_DEVICE_MAX_MEM_ALLOC_SIZE` 限制；非 AMD 的 RX `bfactor` 降为 4，使每次程序执行的 OpenCL kernel 提交次数从 64 降到 16。
- RX/CN 生成器只生成一条逻辑线程配置；非 AMD 的 lane 拆分在实际 worker 创建时完成，AMD 行为保持不变。

### `src/backend/opencl/OclThread.cpp`、`OclThread.h`

- `OclThread::split()` 按 lane 数生成等分 intensity 的副本，仅由 worker 在内部使用；用户显式写出的 `threads` 配置不会被隐式改写。

### `src/backend/opencl/OclWorker.cpp`、`OclWorker.h`

- OpenCL worker 为非 AMD 的 RX/CN 创建 1–4 个 lane runner；每个 lane 有独立队列和缓冲区，共享同一个 worker 的 nonce 区间和输出提交逻辑。
- RX 的 lane intensity 以 64 为步长、CN 以 worksize 为步长选择最大可行 lane 数；结果数组由固定 `[2][0x100]` 改为按 runner 数动态分配。
- 完成一轮后不再额外调用 `std::this_thread::yield()`。

### `src/backend/opencl/interfaces/IOclRunner.h` 及各 runner

- 增加 `submit()`/`collect()` 语义；`run()` 保留为 `submit()` + `collect()` 的兼容包装。
- CryptoNight、RandomX VM、KawPow runner 均实现非阻塞提交与结果收集；`OclRxBaseRunner` 阻塞读取输出后移除多余的 `OclLib::finish()`。

### `src/backend/opencl/runners/tools/OclSharedData.cpp`、`OclSharedData.h`

- 新增 `uploadDataset()`，在设备级互斥锁内按 job seed 判断是否需要上传数据集；同一设备的多个 runner/lane 不再重复执行主机到显存的完整数据集复制。

### `src/crypto/common/VirtualMemory.cpp`

- 大页分配失败后，对任意对齐的 mmap 回退区间尝试透明大页；先裁剪到 2 MiB 对齐的内部区间再调用 `adviseLargePages()`，使 `MADV_COLLAPSE` 有合法对齐范围。分配失败时保留 64 字节对齐回退。

### `src/config.json`

默认 OpenCL 配置改为 `enabled: true`、`platform: "auto"`。

### `doc/build/CMAKE_OPTIONS.md`

记录 `XMRIG_TUNE` 的用途和限制。

## 4. 建议构建方式

Ubuntu 目标机建议保留 hwloc，以便获得正确的 L2/L3 与线程亲和性信息，并安装对应开发包：

```sh
sudo apt install build-essential cmake libhwloc-dev

cmake -S . -B build-ivy \
  -DCMAKE_BUILD_TYPE=Release \
  -DWITH_HWLOC=ON \
  -DWITH_OPENCL=ON \
  -DWITH_TLS=OFF \
  -DXMRIG_TUNE=ivybridge

cmake --build build-ivy -j4
```

如果构建产物只打算在 Ivy Bridge 上运行，可进一步用 `-DWITH_AVX2=OFF -DWITH_VAES=OFF` 去除不会被选中的编译路径；这不改变运行时分派语义。默认仍然建议保留这些选项，以维持源码与上游的可追踪性。

## 5. 验证计划与当前状态

本轮在 Windows 宿主机上的 MinGW CMake 配置停在 C/C++ 编译器 ABI 检测阶段并被终止，因此**没有完成编译验证**，也没有在 i5-3570 / HD 2500 实机上运行基准测试。以下命令留给目标机验证：

```sh
# 1. 启动日志应报告 AES、SSE4.1、AVX，且没有 AVX2/AVX-512
./build-ivy/xmrig --bench=1M

# 2. 用相同 seed 比较不同构建配置的结果哈希，确认计算路径一致
./build-ivy/xmrig --bench=1M --seed=0000000000000000

# 3. 单独测量自动线程数与显式 4 线程的差异
./build-ivy/xmrig --bench=1M -t 3
./build-ivy/xmrig --bench=1M -t 4

# 4. 确认 OpenCL 是否真正枚举到 HD 2500，并观察双队列是否启动
./build-ivy/xmrig --bench=1M --opencl
```

验收时应记录：编译器版本、完整 CMake 配置、启动日志中的 CPU 标志、是否启用 huge pages、不同线程数的 h/s、以及相同 seed 下的 benchmark hash。没有这些数据前，不对 Ivy Bridge 的绝对性能或某条路径的优劣作断言。

## 6. GPU 验证与 Linux 底层调优

先在目标机确认 OpenCL 运行时是否真实存在：

```sh
clinfo -l                       # 是否存在平台及 GPU 设备
RUSTICL_ENABLE=crocus clinfo -l # 若使用 Mesa Rusticl/crocus
```

若 `clinfo -l` 看不到 HD 2500，则无需继续尝试 XMRig 的 GPU 路径；应安装或构建可用的 OpenCL 运行时后再验证。运行时可用时，以启动日志中的 `OPENCL` 平台和 `OPENCL GPU` 设备行作为设备枚举依据，并检查是否报告 `OPENCL READY`。

Linux 底层调优沿用并依赖以下已有机制，不通过软件模拟扩大硬件能力：

- 大页与锁定内存：`--huge-pages`、`--huge-pages-jit`、`ulimit -l unlimited`，以及代码中的 `mmap(MAP_HUGETLB)`、`mlock` 和 `madvise(MADV_COLLAPSE/MADV_HUGEPAGE)`。
- CPU 亲和性与拓扑：启用 hwloc 后使用缓存层级和核心拓扑；`--cpu-affinity` 和线程配置可固定 CPU，避免 GPU worker 与挖矿线程争抢同一逻辑核。
- 调度：代码已提供 `SCHED_IDLE/SCHED_BATCH` 与优先级设置；一般负载下不要为了压低延迟随意改成实时调度。
- OpenCL 主机线程默认不绑定 CPU，也不设置高于普通进程的优先级；Linux 普通用户无法通过 `nice` 提升到负值，因此仓库不依赖需要 root 的实时调度假设。
- 编译期：仅使用 `-mtune=ivybridge` 调整调度；若产物只面向 Ivy Bridge，可同时关闭 `WITH_AVX2` 和 `WITH_VAES` 以去除不可执行的编译路径。
- 系统级隔离（可选）：`isolcpus`、`nohz_full` 等内核启动参数应先在目标机验证，不在仓库中默认修改系统配置。
