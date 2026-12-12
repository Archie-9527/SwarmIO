# BaM 同步与异步读数据采集

在 GPU + 单 DSA SwarmIO 测试机运行。沿用当前已绑定的 SwarmIO 设备，采集期间让该设备只服务这一组 benchmark。脚本在每轮前核对设备 BDF、PCI ID、单 DSA DMA 设置及模块参数。脚本顺序运行测试。

## 构建三个二进制

原版需要一份无插桩的吞吐程序和一份带插桩的分析程序。两份都用历史基线构建函数，将故障检查间隔设为 4096，保留故障退出。异步程序用 `BAM_IO_PROFILE=OFF` 构建，通过运行时参数开启分段采样。已构建这三份二进制时可直接开始采集。首次构建时，同步两个 BaM 分支的新提交，设置已验证的 `cuda_root` 和 `cccl`，从 `~/SwarmIO` 运行下面的命令。

~~~bash
git -C bam switch v2-baseline

CMAKE_ARGS="-DCMAKE_CUDA_COMPILER=$cuda_root/bin/nvcc \
-DCUDA_NVCC_EXECUTABLE=$cuda_root/bin/nvcc \
-DCUDA_TOOLKIT_ROOT_DIR=$cuda_root -Dcuda_cccl_include=$cccl" \
python3 - <<'PY'
from pathlib import Path
import os
import sys

sys.path.insert(0, str(Path("script/baseline").resolve()))
import benchmark

cuda_flags = os.environ["CMAKE_ARGS"]
for profile in ("off", "on"):
    os.environ["CMAKE_ARGS"] = f"{cuda_flags} -DBAM_IO_PROFILE={profile.upper()}"
    benchmark.BUILD = Path(f"bam/build-study-baseline-{profile}").resolve()
    benchmark.build_benchmark()
PY

git -C bam switch v2-async-io
cmake -S bam -B bam/build-study-async \
  -DCMAKE_BUILD_TYPE=Release -DBAM_IO_PROFILE=OFF -Dno_module=ON \
  -DCMAKE_CUDA_COMPILER="$cuda_root/bin/nvcc" \
  -DCUDA_NVCC_EXECUTABLE="$cuda_root/bin/nvcc" \
  -DCUDA_TOOLKIT_ROOT_DIR="$cuda_root" -Dcuda_cccl_include="$cccl" &&
cmake --build bam/build-study-async --target async-io-benchmark-module --parallel
~~~

## 采集

在 BaM 的异步分支上运行采集器。每次只测一种粒度，512 B 对应 SwarmIO 时序单元 `io_unit_shift=9`，4 KiB 对应 `io_unit_shift=12`。两次都沿用 **512 B namespace LBA**，4 KiB 主 READ 使用 8 个 LBA。切换实例后确认 `$device` 和 `$bdf`。脚本只读检查当前生效的时序单元，会在粒度不匹配时停止。

~~~bash
collect_bam_io() {
  local bytes="$1"
  sudo python3 script/collect_bam_io.py \
    --baseline bam/build-study-baseline-off/bin/nvm-block-bench \
    --baseline-profile bam/build-study-baseline-on/bin/nvm-block-bench \
    --async-binary bam/build-study-async/bin/nvm-async-io-bench \
    --device "$device" --bdf "$bdf" --io-bytes "$bytes" \
    --qps 256 --queue-depth 512 --windows 8 \
    --out "results/bam-io-study-$bytes-$(date +%Y%m%d-%H%M%S)"
}
~~~

在 512 B 实例上运行 `collect_bam_io 512`。该轮结束后切换到 4 KiB 实例，更新设备变量，再运行 `collect_bam_io 4096`。

默认每个吞吐点跑三次，两边应用 block 都是 64 线程。每个粒度先从无插桩结果选实测最高 IOPS 点和第一个达到该值 95% 的点，然后单独采样。异步最高点额外测 128、256 线程/block 的服务布局。这两个布局也会改变应用 block，结果体现整套布局的资源和时间变化。用 `--windows 1,8` 加入每线程一条在途请求的异步对照，用 `--dry-run` 查看无插桩命令。

原版每线程串行读固定 LBA，源地址范围为历史基线的 128 MiB。异步版读不重复的页，并由应用线程复制数据。两组在同一粒度下用相同数量的逻辑读，可以对比应用线程需求、物理命令速率和发布等待。逻辑 IOPS 的差异同时受这两种地址、数据消费方式和附加 READ 覆盖率影响。

## 输出

| 文件 | 用途 |
| --- | --- |
| `manifest.json`、`*-CMakeCache.txt`、`raw/` | 设备参数、构建记录、二进制哈希、每轮完整命令与日志 |
| `runs.csv` | 每轮 IOPS、附加 READ、状态和同配置的采样相对吞吐变化 |
| `throughput.csv`、`peak.csv` | 线程扫描的中位数及范围、实测最高点、首个 95% 点。峰值落在已测线程数最大点时，饱和点仍需验证。 |
| `stages.csv` | 各阶段的样本数、总时间及均值，时间单位为 ns。 |
| `sq-lock.csv` | 原版抢锁、立即返回、轮询后被其他线程发布这三条路径的线程数和耗时 |
| `resources.csv` | 异步 SQ/CQ 的 block、lane、warp 数，入口所在 SM，整 kernel 的寄存器、共享内存及驻留上限 |

原版 `cq_poll_until_own_cqe` 包含等设备完成和搜索自己 CQE 的时间。异步 `cq_consume_batch` 统计服务线程已看到 CQE 后的读取、检查和状态处理，也提供按 CQE 数归一化的行。应用侧的 `app_check_pending` 和 `app_check_complete` 分别反映查状态和消费完成结果的代价。一次 doorbell 的 MMIO 时间是 GPU 发出指令的区间。不同计时区间可能重叠，均值应按各自的样本分母解读。

资源表里的 `entry_sms` 是该角色的 block 开始执行时实际落到的 SM 数，SQ、CQ 以及应用 block 可以共享 SM。`max_blocks_per_sm` 是 CUDA 对整个 cooperative kernel 的驻留上限。两项一起说明服务的驻留布局。正式吞吐使用 `throughput.csv`，诊断值结合 `runs.csv` 的 `profile_overhead_pct` 检查采样扰动。
