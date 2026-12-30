# SwarmIO 只读 FTL

本文的调度说明以阶段一的 `ftl_timing_engine=legacy` 为准。新分支支持在加载时选择 [阶段二事件调度和阶段四缓存](read-ftl-stage2-stage4.zh-CN.md)，包括独立开关、消融配置和统计口径；事件引擎的 Opt2 细粒度统计、快速路径和独立 Channel 方案见 [Opt2 设计](read-ftl-stage2-opt2.zh-CN.md)。

`v2-readftl` 在同一个模块中提供两种时序后端。在配置文件的 `[load]` 段设置 `model_type`，也可以用 `scripts/load.sh --model-type` 覆盖。切换时先排空并卸载，不能在运行中的设备上修改映射或时钟。

| 配置 | 作用 |
| --- | --- |
| `simple` 或 `simple_timing_model` | 缺省使用原版调度算法，保留读写能力。按 `target_miops`、`target_latency`、`num_sched_insts` 和 `block_size` 设置吞吐与延迟 |
| `read_ftl` | 共享一个只读 FTL，按地址与设备状态直接计算完成时间。忽略上述 simple 参数。禁止 `skip_io=1` |

## 准备数据

[示例配置](../configs/read-ftl.conf) 沿用单 DSA 的 CPU、内存和队列设置。先核对目标机器的预留物理内存、CPU 和 DSA 归属。24 GiB 预留区的前 4 GiB 留给控制器，后 20 GiB 是数据区。

- `preload=existing` 保留数据区内容。仅在该区域已有数据时使用。可以先用 simple 模式向相同 LBA 范围写入数据，确认写入完成并排空后卸载，再用相同内存配置加载 read_ftl。模块无法验证原内容或跨重启保存数据。
- `preload=pattern` 会在设备上线前**覆盖指定数据区**。只在可覆盖的实验区使用。每个小端 64 位字等于它在数据区内的序号，字节偏移 512 处的值为 64。首次功能验证可将 `valid_bytes` 改成 `268435456`，使用 256 MiB 前缀。
- `valid_bytes` 为已准备的连续前缀，必须按 512 B 对齐。0 表示整个 Namespace 已准备好，配合 pattern 会覆盖全部 20 GiB。超出有效前缀的读返回未写入块错误，超过 Namespace 的读返回 LBA 越界。写入、清零和 DSM 返回写保护。FLUSH 不传输数据并切断批内合并。

## 构建和切换

环境准备沿用[基线说明](v2-baseline.zh-CN.md)。以下命令在 Linux 实验机的仓库根目录运行，构建脚本会安装模块。两种后端可以复用同一个构建。

```bash
export KERNELDIR=/lib/modules/$(uname -r)/build
export IDXD_INCLUDE=/path/to/matching-linux-6.8/drivers/dma/idxd
bash scripts/build.sh -i configs/read-ftl.conf --clean
modinfo -F vermagic ./build/swarmio.ko
bash scripts/load.sh -i configs/read-ftl.conf
cat /sys/module/swarmio/parameters/model_type
cat /proc/swarmio/read_ftl
```

普通构建在仓库的 `build/` 下生成 `swarmio.ko`、`Module.symvers`、`modules.order` 和各子目录的对象及命令文件，例如 `build/src/ftl/model.o`、`build/src/.main.o.cmd`。其中的源码和头文件是符号链接。构建脚本仍会安装模块，加载脚本继续使用系统中的 `swarmio`。

首次切换建议加 `--clean`，同时清理旧版在仓库根目录和源码目录中留下的 SwarmIO 编译文件。仅需清理时运行 `sudo make clean`。清理保留已安装的模块和 BaM 的独立构建目录。已加载的模块需要正常排空、卸载并重新加载才能切换版本。

仅使用 Linux NVMe 驱动时，停止读请求并卸载后可切回基线。

```bash
bash scripts/load.sh --unload
bash scripts/load.sh -i configs/baseline-single-dsa.conf
cat /proc/swarmio/read_times
```

如果绑定了 BaM，先按[基线说明](v2-baseline.zh-CN.md)排空 SwarmIO，再卸载 BaM，最后卸载 SwarmIO。BaM 测试先确认虚拟设备 BDF 和 libnvm 构建。下例在已绑定 BaM、已加载 read_ftl 时运行。

```bash
export BAM_GPU=0 BAM_CACHE_SIZE=512M BAM_DATA_SIZE=128M BAM_RANDOM=true
cat /proc/swarmio/read_ftl
bash scripts/run_bam-block-bench.sh -j 64 -q 8 -l 512
cat /proc/swarmio/read_ftl
```

默认 BaM 工作集 112 GiB 超出示例的容量。随机读允许从最后一个扇区起读，需满足 `工作集字节数 + 请求长度 − 512 ≤ valid_bytes`。顺序读按线程数乘请求长度检查。`scripts/run_bam.sh` 会在各测点保存 `.ftl.before` 和 `.ftl.after` 快照。已有的 `script/baseline/` 实验程序仍使用自己的基线加载参数。

## 映射与调度

[模型实现](../src/ftl/model.c) 参考 NVMeVirt 的 `conv_ftl` 物理页合并以及 `ssd_advance_nand` 的资源依赖。NVMe LBA 固定为 512 B，单条 READ 上限为 128 KiB。先按逻辑页切分，再按物理页编号分组。默认映射从低位到高位依次为 Subpage、Channel、LUN、Plane、Page、Block，支持非二次幂 Channel 数。

- `mapping_policy=striped` 用算术计算冻结的条带化 L2P。`table` 将相同布局存入每 LPN 8 字节的只读表。示例的 4 KiB 逻辑页需要另分配 40 MiB 系统内存。当前不支持导入任意布局、在线写入、GC 或磨损均衡。
- PPA 决定模型中的资源竞争。Worker 继续按 LBA 和原始 PRP 用 CPU 或 DSA 搬运数据。Page Buffer 只保存页标识和就绪时间。模型等待与实际搬运可以重叠，目标时刻和数据就绪两个条件都满足后才可发布 CQE。
- Channel 数上限 256，每 Channel 最多 256 个 LUN，每 LUN 最多 16 个 Plane。物理页为逻辑页的整数倍，逻辑页为 512 B 的整数倍。每物理页最多 32 KiB，使用一个 64 位掩码记录输出扇区并集。几何容量必须小于等于后备区，按几何容量报告 Namespace 大小。
- 每 Dispatcher 有可容纳 1024 个逻辑页片段的工作区，空间不足时在命令边界拆批。开启 `coalesce_sqe=1` 和 `use_agg_timing_update=1` 才有跨命令批内合并。单条模式复用同一核心。每条命令始终独立完成。
- `enable_page_coalescing` 控制跨命令同页合并。`enable_inflight_merge` 和 `enable_page_buffer` 分别控制未就绪和已就绪的同页复用。后两种命中仍占用 Channel 和 PCIe。关闭合并后，同一请求内部仍合并同页片段。
- 同一 Channel 内按页组首次出现的顺序预约。忽略 NAND 命令传输，独立 LUN 可以同步启动阵列读。LUN 到本次输出结束才释放，同一 Channel 的数据输出串行。每个 Plane 独立缓存最后预约的一页，不额外提供阵列并行度。
- 对每个请求取所有页组的最晚输出时间，批内按就绪时间、原始序号排序，再按主机请求长度预约全局 PCIe。跨批按取得锁的顺序执行。单时间戳模型不回填空闲区间，可能高估排队。每条 Channel 各用一把锁，PCIe 单独加锁，不嵌套或持锁等待模拟时间。

## 阶段一配置与服务器验证

旧配置继续使用 Channel 优先、512 B 输出和关闭采样的默认值。切换布局只改变时序模型访问的物理资源，后备数据、主机 LBA 和 DMA 长度保持不变。阶段一不使用跨批次回填、Multi-plane、DRAM Cache 或 ECC。

### 布局和输出粒度

在 `configs/read-ftl.conf` 的 `[load]` 中修改以下字段，排空旧设备后重载。修改 `[build]` 才需要重新构建。

| 参数 | 默认值 | 可选值与约束 |
|---|---|---|
| `mapping_policy` | `striped` | `striped` 等同于 `channel_first`，另有 `lun_first`、`plane_first`、`random`。旧的 `table` 等同于 Channel 优先加查表 |
| `mapping_mode` | `auto` | `auto` 对随机和旧 table 使用查表，其余用算术计算。可将所有策略指定为 `table` 做同条件对照。`random` 和旧 table 拒绝 `arithmetic` |
| `mapping_seed` | 42 | 32 位无符号数。仅影响随机布局。相同种子和几何参数给出相同排列 |
| `nand_output_granularity_bytes` | 512 | 至少 512，必须是 2 的幂且整除物理页。16 KiB 页可选 512、1024、2048、4096、8192、16384 |
| `stats_sample_rate` | 0 | 0 关闭附加时延采样。正整数 N 表示每 N 个成功读请求采一次，调度批次独立采样。需要用 `[build]` 的 `profile_req=1` 编译 |

顺序布局均先填满当前物理页内的 Subpage，再按下表的顺序变化，最后是 Page、Block。

| 策略 | 先变化的三个维度 | 示例几何下，SLBA 0、32、64 对应的 (Channel, LUN, Plane) |
|---|---|---|
| `channel_first` | Channel、LUN、Plane | (0,0,0)、(1,0,0)、(2,0,0) |
| `lun_first` | LUN、Channel、Plane | (0,0,0)、(0,1,0)、(0,2,0) |
| `plane_first` | Plane、Channel、LUN | (0,0,0)、(0,0,1)、(1,0,0) |

`plane_first` 只改变地址分布。同一 LUN 的两个 Plane 仍共用阵列资源。`random` 在初始化时对整个 Namespace 的物理子页槽位做 Fisher–Yates 排列，每个 LPN 唯一对应一个槽位。默认逻辑页为 4 KiB，同一 LPN 内的八个 512 B 扇区依然相邻。随机布局可能改变同页合并率。若只使用有效前缀，随机排列仍覆盖整个物理空间。

输出粒度只控制 Page Buffer 经 Channel 输出的数据量。每个物理页组先合并请求扇区掩码，再按页内对齐的输出单元取并集。跨页独立计算。每个主机命令仍按原长度预约 PCIe 和执行数据搬运。两次独立的 Page Buffer 命中仍分别占用 Channel。

### 推荐验证顺序

1. 在仓库根目录先运行下文的本地测试。按前文构建并安装模块，确认预留内存、已有数据、DSA 与 CPU 配置。先使用默认值，保存 `cat /proc/swarmio/read_ftl` 输出。
2. 固定 `mapping_mode=table` 和请求序列，依次测试三种顺序布局与固定种子的随机布局。用顺序访问或固定步长观察各 Channel 的 groups，均匀随机读的总体 IOPS 可能接近。若希望隔离查表成本，固定 `channel_first` 比较 arithmetic 与 table。
3. 恢复默认布局，切换输出粒度。对齐的单页冷读应符合下表。其余参数沿用示例，无排队、无命中。两条 512 B 命令同批访问扇区 0 和 1 时，4 KiB 粒度合计输出 4096 B，换成 0 和 8 则输出 8192 B。
4. 需要分析完成偏差时，重新以 `profile_req=1` 编译并设置 `stats_sample_rate=1024`。短测试可设 1。采样有锁和记录开销，吞吐对照应统一编译选项和采样率。

| 512 B 冷读的输出粒度 | Channel 传输时间 | 目标时延 | Channel 输出量 / 主机字节数 |
|---:|---:|---:|---:|
| 512 B | 250 ns | 4758 ns | 1 |
| 1 KiB | 500 ns | 5008 ns | 2 |
| 2 KiB | 1000 ns | 5508 ns | 4 |
| 4 KiB | 2000 ns | 6508 ns | 8 |
| 16 KiB | 8000 ns | 12508 ns | 32 |

### 统计口径

`/proc/swarmio/read_ftl` 的全量计数器只在模型复位或重新加载时清零。读取不清零。可在排空后用前后两次快照差值计算同一轮的指标。若控制器中间复位，请用复位后的统计。最大值和分位数不能相减。旧的 `/proc/swarmio/stat` 仍保持原行为。

- `requested_bytes` 按页组对 512 B 扇区去重，`channel_bytes` 在去重后按粒度扩展，`array_bytes` 是未命中次数乘物理页大小。阵列和 Channel 读放大分别除以 `host_bytes`。请求合并可使 Channel 比值小于 1。
- `array_busy_ns` 是各 LUN 阵列读服务时间之和，`channel_busy_ns` 是各 Channel 输出服务时间之和。并行资源相加可以大于墙钟时间。每条 channel 记录本通道统计，总量见 array_bytes 行。
- `lun_wait_ns` 累计每个页组从映射就绪到 LUN 空闲的等待时间，`channel_wait_ns` 只计 LUN 和数据都准备好之后的 Channel 等待。单时间戳模型仍可能高估等待。`pcie_busy_ns` 和 `pcie_wait_ns` 按主机命令累计。
- `model_latency_ns / host_reads` 为全量平均模型时延，`max_model_latency_ns` 为累计最大值。s6 脚本保存新增配置、读放大、平均时延和计数器，兼容旧快照。
- 开启采样时，`metric=model` 和 `actual` 分别从模型接收请求算到目标时刻和实际 CQE 发布，均不包括 GPU 提交到模型接收之前的等待。`lateness` 为 CQE 超过目标的时间。`copy` 从现有 Worker 记录的最后一段提交时间算到复制完成。`schedule_batch` 是一次调度调用经过的墙钟时间，含锁等待，不能当作单请求 CPU 时间。
- 每个完成线程与 Dispatcher 分别维护采样间隔。每行给出样本数、总和、峰值及 P50、P95、P99、P99.9 的直方图估计上界。0–15 ns 精确计数，之后每个倍增区间分 8 桶。样本数为零时不解读分位数。采样只统计已回收的读请求，单独的批次统计可含非读命令。

## 指标与验证

时间单位为 ns，带宽单位为十进制 B/s。示例配置的控制器与映射耗时 500 ns，阵列读取 4000 ns，每 Channel 带宽 2.048 GB/s，PCIe 带宽 64 GB/s。`/proc/swarmio/read_ftl` 给出的数值仅用于对照，不会再次加到动态调度结果中。

| 对齐、冷缓存、单页读 | 参考 sched_delay | 参考 min_delay | 空载模型延迟 |
| --- | ---: | ---: | ---: |
| 512 B | 532 | 4226 | 4758 |
| 4096 B | 2000 | 4564 | 6564 |

统计为累计值。控制器正常复位排空后清空缓存、资源时钟和统计，保留映射与数据。并发采样按资源分别加锁，建议在负载结束后核对 `groups = array_reads + hits + inflight`。读放大为 `array_reads × flash_page_bytes / host_bytes`。模型统计的 host_reads 是已预约读数，端到端吞吐以实际完成数为准。

本地验证无需 GPU 或内核模块。

```bash
python3 -m unittest discover -s tests -p 'test_read_ftl.py'
python3 -m unittest discover -s tests -p 'test_stability.py'
```

Linux 实机验收还需检查跨页数据内容、写保护、设备复位、CPU 与 DSA 路径、持续队列回压及模型目标到 CQE 的超时量。本地调度回放无法确定实际 MIOPS。
