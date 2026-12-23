# SwarmIO 只读 FTL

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
bash scripts/load.sh -i configs/read-ftl.conf
cat /sys/module/swarmio/parameters/model_type
cat /proc/swarmio/read_ftl
```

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

[模型实现](../src/ftl/model.c) 参考 NVMeVirt 的 `conv_ftl` 物理页合并以及 `ssd_advance_nand` 的资源依赖。NVMe LBA 固定为 512 B，单条 READ 上限为 128 KiB。先按逻辑页切分，再按物理页编号分组。映射从低位到高位依次为 Subpage、Channel、LUN、Plane、Page、Block，支持非二次幂 Channel 数。

- `mapping_policy=striped` 用算术计算冻结的条带化 L2P。`table` 将相同布局存入每 LPN 8 字节的只读表。示例的 4 KiB 逻辑页需要另分配 40 MiB 系统内存。当前不支持导入任意布局、在线写入、GC 或磨损均衡。
- PPA 决定模型中的资源竞争。Worker 继续按 LBA 和原始 PRP 用 CPU 或 DSA 搬运数据。Page Buffer 只保存页标识和就绪时间。模型等待与实际搬运可以重叠，目标时刻和数据就绪两个条件都满足后才可发布 CQE。
- Channel 数上限 256，每 Channel 最多 256 个 LUN，每 LUN 最多 16 个 Plane。物理页为逻辑页的整数倍，逻辑页为 512 B 的整数倍。每物理页最多 32 KiB，使用一个 64 位掩码记录输出扇区并集。几何容量必须小于等于后备区，按几何容量报告 Namespace 大小。
- 每 Dispatcher 有可容纳 1024 个逻辑页片段的工作区，空间不足时在命令边界拆批。开启 `coalesce_sqe=1` 和 `use_agg_timing_update=1` 才有跨命令批内合并。单条模式复用同一核心。每条命令始终独立完成。
- `enable_page_coalescing` 控制跨命令同页合并。`enable_inflight_merge` 和 `enable_page_buffer` 分别控制未就绪和已就绪的同页复用。后两种命中仍占用 Channel 和 PCIe。关闭合并后，同一请求内部仍合并同页片段。
- 同一 Channel 内按页组首次出现的顺序预约。忽略 NAND 命令传输，独立 LUN 可以同步启动阵列读。LUN 到本次输出结束才释放，同一 Channel 的数据输出串行。每个 Plane 独立缓存最后预约的一页，不额外提供阵列并行度。
- 对每个请求取所有页组的最晚输出时间，批内按就绪时间、原始序号排序，再按主机请求长度预约全局 PCIe。跨批按取得锁的顺序执行。单时间戳模型不回填空闲区间，可能高估排队。每条 Channel 各用一把锁，PCIe 单独加锁，不嵌套或持锁等待模拟时间。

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
