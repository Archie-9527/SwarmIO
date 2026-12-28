# BaM + SwarmIO 单 DSA / 双 DSA 编译

单 DSA 和双 DSA 的 `[build]` 配置相同，使用同一个 `swarmio.ko` 和 `libnvm.ko`。
DSA 数量、service unit 数量、CPU 绑定及模型 I/O 单元都是加载参数，不必分别编译。
脚本面向当前 Ubuntu 22.04、运行中的 6.8 内核、RTX PRO 5000 Blackwell（sm_120）环境。

## 编译前准备

在服务器 SwarmIO 项目目录执行，不需要 `cd ~/`。先停止应用、卸载挂载点，并正常卸载旧实例和 libnvm。
脚本会检查模块是否仍加载；不会替你停止应用、强制卸载模块或切换 BaM 提交。
当前 BaM 必须是你准备使用的兼容版本，应用/Baseline 的故障退出路径需使用包含对应修复的版本。

需要 gcc-12、g++-12、make、CMake、git、binutils/readelf、kmod/modinfo，
匹配运行内核的 kernel headers、完整 IDXD 私有头目录，以及已安装的 CUDA toolkit 和 NVIDIA DKMS 构建依赖。
`nvidia-smi` 的 CUDA Version 表示驱动支持能力；实际编译以 `CUDA_ROOT/bin/nvcc --version` 为准。

如不记得路径，可以先只读查找：

```bash
uname -r
modinfo -F version nvidia
find /usr/src /home/zhaohq/swarmio-deps -type f -name idxd.h 2>/dev/null
find /usr/src -type f -name nv-p2p.h 2>/dev/null
find /var/lib/dkms/nvidia -type f -name Module.symvers 2>/dev/null
```

IDXD 需使用匹配当前发行版内核源码的 `drivers/dma/idxd/` 整个目录，不能只复制单个 `idxd.h`。
NVIDIA 头文件需匹配当前驱动；Module.symvers 需匹配当前内核和驱动，不能选择其他内核目录下的同名文件。
该编译脚本不会修复或替换系统的 `idxd.ko`；之前 EVL 空指针的内核驱动补丁需独立保留。

## 执行

替换以下三个源码/符号表路径后执行。使用 `sudo env` 显式传参，避免 sudo 丢失构建环境变量。

```bash
sudo env \
  IDXD_INCLUDE=/匹配内核源码/drivers/dma/idxd \
  NVIDIA=/匹配NVIDIA源码/包含nv-p2p.h的目录 \
  NVIDIA_SYMVERS=/当前内核对应的NVIDIA/Module.symvers \
  CUDA_ROOT=/usr/local/cuda \
  CUDA_ARCH=120 CC=gcc-12 CXX=g++-12 JOBS=4 \
  bash script/baseline/build_bam_swarmio.sh --install
```

可以先加 `--dry-run` 查看命令；该模式不访问 GPU、不校验依赖、不创建文件，也不执行构建。
不加 `--install` 时只在工作区构建：BaM 仍会复制产物到 `bam/Release/`，SwarmIO 不安装到系统模块目录。
`--install` 会在全部构建检查通过后安装 SwarmIO 并执行 depmod，**不会加载模块或创建虚拟盘**。

脚本显式固定 CUDA/CMake/FindCUDA 路径、NVIDIA 头和符号表，并沿用两个 baseline 配置的编译选项：
256 QP 上限、1024 SQE 合并、32768 worker 队列、真实 SQ/payload DMA、batch worker、原始交错 QID 布局和 CAS 时序更新。
无需重复编译分别适配 512B / 4KB 应用请求；namespace 当前仍是 512B 逻辑块。

## 产物与日志

| 路径 | 内容 |
|---|---|
| `build/swarmio.ko` | 两种 DSA 配置共用的 SwarmIO 模块 |
| `bam/Release/module/libnvm.ko` | 支持 NVIDIA GPU 映射的 BaM 模块 |
| `bam/Release/bin/nvm-block-bench` | 原始 BaM benchmark，仅编译，不运行 |
| `bam/build-app-stack/<内核>-sm120/` | 独立 CMake 构建目录，不复用旧 `bam/build` 缓存 |
| `results/build-stack/<时间>/build.log` | 源码版本、编译器、依赖路径、构建输出、vermagic 和 Build ID |

脚本检查两个模块的 vermagic，并确认 libnvm 包含 NVIDIA 模块依赖。
这些检查不能代替服务器实际加载和应用数据正确性验证。

## 编译完成后按需加载

以下命令不是编译脚本自动执行的内容。先确认旧实例已卸载，再任选一种：

```bash
# 单 DSA：dsa0，4 SU，CPU 8–15
sudo bash scripts/load.sh -i configs/baseline-single-dsa.conf \
  --memmap-start 4G --memmap-size 24G --cpus 8-15 \
  --block-size 512 --target-miops 80 --target-latency 50000 \
  --dma-batch-size 32 --dsa-wq-sizes 2,30 --num-dma-descs-per-worker 30
```

```bash
# 双 DSA：dsa0+dsa2，8 SU，CPU 8–15 / 28–35；原始交错均分
sudo bash scripts/load.sh -i configs/baseline-dual-cpu-dsa.conf \
  --memmap-start 4G --memmap-size 24G --cpus 8-15,28-35 \
  --block-size 512 --target-miops 80 --target-latency 50000 \
  --dma-batch-size 32 --dsa-wq-sizes 2,30 --num-dma-descs-per-worker 30
```

普通文件系统/CPU 应用使用 Linux nvme 驱动；仅使用 BaM 接口的 GPU 应用才继续绑定 libnvm：

```bash
sudo bash scripts/load_bam.sh 0001:10:00.0
```

这里双 DSA 使用原模块交错均分，不包含 Baseline 的隔离加权实验修改。
