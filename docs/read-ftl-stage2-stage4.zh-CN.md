# 只读 FTL 阶段二与阶段四

优化分支 `v2-readftl-stage2-opt` 基于 `v2-readftl-stage2-stage4` 的 `ff84ab5`。未引入阶段三 Multi-plane Read，多个 Plane 仍共享同一 LUN 的阵列资源。下一阶段 Opt2 的统计、快速路径、批量 LOOKUP、独立 Channel 时钟和静态 Worker 分区见 [Opt2 设计与参数](read-ftl-stage2-opt2.zh-CN.md)；原有 Global 引擎仍是默认路径。Opt3 的完成流、有序归并、共享原子消减和接纳路径优化见 [Opt3 设计与参数](read-ftl-stage2-opt3.zh-CN.md)。

## 快速使用

[示例配置](../configs/read-ftl.conf) 默认采用 `legacy`。旧配置缺少这些字段时也走 `legacy`。仅启用阶段二的最小改动是在已有 `[load]` 段中设置 `ftl_timing_engine=event_driven`。下面是同时启用调度、流水线和两种缓存的示例。替换同名键，保留机器相关设置。

```ini
[load]
model_type=read_ftl
mapping_mode=table
ftl_timing_engine=event_driven
channel_schedule_policy=ready_first
enable_channel_backfill=1
enable_pending_merge=1
enable_output_coalescing=1
page_buffer_slots=2
enable_nand_pipeline=1
enable_dram_cache=1
enable_dram_fill_merge=1
enable_l2p_cache=1
enable_dram_timing=1
enable_dram_contention=1
ftl_metadata_backend=system_ram
```

所有新参数都是加载参数。切换前按[原有卸载顺序](v2-baseline.zh-CN.md)停止请求、排空并卸载，修改这些参数不需要重新编译。要回到阶段一，可直接加载原阶段一配置。仅把引擎改回 `legacy` 却保留开启的事件特性会被拒绝。

## 生成消融配置

在仓库根目录运行。将 `--base` 指向服务器已经验证过的配置。生成器要求输出目录尚不存在，不调用 sudo，不加载模块。

```bash
python3 -B scripts/read_ftl_ablation.py \
  --base configs/read-ftl-test.conf --out results/ablation-01
diff -u results/ablation-01/slots.conf results/ablation-01/pipeline.conf
```

当前共 27 组配置，统一使用 `mapping_mode=table`、`ftl_metadata_backend=system_ram`、`nand_command_ns=0`，沿用原来的物理布局、阶段一开关、缓存尺寸、编译参数、预加载和机器设置。因此 `legacy.conf` 也使用查表，对照原来的算术映射时请直接使用原配置。若要观察输出合并，保留至少一种同页复用机制。原有 16 组保持不变，新增 Opt2 的 Global 单项开关和 Channel-local 单 Worker/四 Worker 对照。

| 对照组（省略 .conf） | 观察内容 |
| --- | --- |
| legacy → event | 切换事件引擎，FCFS、单槽、无额外合并、无缓存 |
| event → ready → backfill | 批内 Ready First，再允许跨批次回填 |
| event → slots → pipeline | 先从单槽变双槽，再单独打开流水线 |
| event → pending 或 output | 分别打开排队合并或输出合并 |
| stage2 | 同时开启 backfill、pipeline、pending、output |
| event、data、mapping、both | 两种缓存的四种开关组合，使用固定时延 |
| both → fill_merge | 只增加数据填充合并 |
| both → dram_timing → dram_contention | 先计 DRAM 时间，再计共享总线竞争 |
| combined | stage2 加两种缓存、填充合并、DRAM 时延和竞争 |
| fastpath、event_batch、pcie_batch | Global 引擎分别打开 512 B 快速路径、LOOKUP 批量、有序 PCIe 批量发布 |
| local1、local4 | 独立 Channel 时钟，单 Worker 与四 Worker 静态分区，关闭 Stage4 缓存反馈 |
| local1_stage2、local4_stage2 | 独立 Channel 状态再加回填、流水线、pending/output 合并和命令耗时 |
| local4_fastpath、local4_batch、local4_pcie_batch | 四 Worker 模式分别叠加单项优化 |
| local4_all | 四 Worker 静态分区叠加 stage2、快速路径、批量 LOOKUP 和 PCIe 批量 |

## 阶段二的事件顺序

[事件引擎](../src/ftl/event.c)按模拟纳秒推进。Dispatcher 先检查命令，在取得 Worker 槽后整条接纳。每条 READ 以逻辑页边界切分，经过 `controller_and_mapping_ns` 后查询缓存和映射。FLUSH 和被拒绝的命令切断批内合并，不清空缓存，也不触发 NAND 操作。

1. 映射完成后，物理页进入对应 LUN 的 Pending Queue，Channel 另外维护按入队顺序排列的输出候选。各 LUN 可以独立启动阵列读。
2. 按物理页索引未输出的请求，区分等待发射和已占用 Page Buffer 的在途读。每个 Plane 有独立槽位，槽位在所有关联输出完成前不可替换。输出一旦启动，扇区掩码即冻结。
3. 用最小堆保存命令、阵列、Channel、缓存等事件。同一时刻先处理已完成的填充，再查新请求，最后仲裁 Channel。每个 Channel 一次只传一次命令或一组数据。非零命令传输优先于本轮的数据仲裁。
4. 所有片段就绪后，主机请求进入 Completion List，按原始请求字节数预约全局 PCIe。即使共享 NAND 输出，每条命令也有独立目标时间和 CQE。Worker、DSA 回调和可选 Committer 必须等到数据搬运完成、目标已发布且已到期。
5. 事件池耗尽时保留 SQ 位置，原命令重试，不部分提交。控制器复位会先暂停服务线程并排空 DMA，再丢弃旧目标、队列和缓存状态，保留静态映射。

| 参数 | 默认值 | 行为与依赖 |
| --- | --- | --- |
| `channel_schedule_policy` | fcfs | FCFS 等待队首，`ready_first` 在队首批次内优先输出已就绪页。批次按 Dispatcher、到达时间和合并边界区分 |
| `enable_channel_backfill` | 0 | 需要 ready_first。后续批次的传输必须能完整放入已知的空闲窗口 |
| `enable_pending_merge` | 0 | 合并尚未占用槽位的同物理页请求 |
| `enable_output_coalescing` | 0 | 尚未开始输出时合并扇区。阵列读期间依赖 `enable_inflight_merge`，阵列就绪后依赖 `enable_page_buffer` |
| `page_buffer_slots` | 1 | 每 Plane 1 至 8 槽。已占用的槽不能被驱逐 |
| `enable_nand_pipeline` | 0 | 至少 2 槽。同 LUN 下一次阵列读可以与上次数据输出重叠，阵列读之间仍串行 |
| `nand_command_ns` | 0 | 新阵列读的命令占用 Channel 的时间，0 表示忽略 |
| `event_pool_entries` | 4096 | 256 至 65536，以逻辑页片段为单位，主机请求池同规模。128 KiB 请求在 512 B 逻辑页下需要 256 个片段 |

阶段一的 `enable_page_coalescing` 控制批内跨命令合并。关闭它仍允许同一主机命令的片段合并。若要完全隔离同页复用，应同时检查 pending、output、inflight、Page Buffer 和 DRAM 填充合并。

## 优化版本的调度与背压

Dispatcher 在接纳锁内为整条读预留全部片段并追加到输入链表。持有时钟锁的 Worker 一次摘走整批输入，释放接纳锁后拆分和排程。Global 每次轮询最多推进 `event_batch_size` 个完整时间戳（默认 128），同一时间戳中的事件不会拆开。其他 Worker 仍可处理数据搬运和 CQ。模拟时钟不会越过尚未处理的事件，迟到的请求从当前时钟开始处理，不回滚已完成的传输。实时运行的到达顺序和请求分批仍会受 CPU 调度影响。

每个 LUN 仅将等待发射的队首加入 Channel 候选队列。零命令耗时下，受阻队首等本 LUN 阵列读或传输结束再重试。有命令耗时时也需在总线可用后重试。FCFS 直接检查通道队首。Ready First 分开维护已发射但尚未就绪的页和已就绪的页，按入队顺序处理同一就绪时间的候选。跨批回填只检查排在候选之前、已知就绪时间的传输。

| 加载参数 | 默认值 | 作用 |
| --- | --- | --- |
| `event_parallel_channels` | 1 | 其他 Worker 可在同一时间戳协助独立 Channel 仲裁。置 0 时全部仲裁由推进时钟的 Worker 完成 |
| `event_pool_backpressure` | 1 | 事件池耗尽或不足以容纳整条请求时暂停派发，至少恢复 32 个片段且能容纳触发暂停的请求后再继续。置 0 仍检查容量，保留逐条失败重试 |
| `event_measure_runtime` | 0 | 开启后测量时钟推进的实际耗时，会引入读钟开销。与 `stats_sample_rate` 独立 |

每个 Channel 单独加锁，仲裁产生的新定时事件由时钟持有者按 Channel 编号加入共享堆。缓存、事件堆和时间戳的推进仍然串行。PCIe 锁仅在发布目标时间及读写 PCIe 统计时使用。上述开关只影响事件引擎。要对照原扫描算法，使用原提交 `ff84ab5`。

本地可执行 `python3 -B scripts/check_event_replay.py --repeat 3`。脚本从 Git 导出 `ff84ab5` 与 `e878e23`，显式打开 Opt2 的每个开关并分别与 Global/无缓存 Channel-local 对照，比较每条请求的目标时间、通道计数、PCIe 计时及原有事件计数，排除变化的元数据大小。每轮包括 9 组 512 B 随机读和 192 组混合负载。`model_MIOPS` 按模型 PCIe 结束时间计算，各变体的 wall 回放速率是单线程用户态中位数；Channel-local 对照只屏蔽 aggregate pending/active 峰值。该测试不含内核、GPU 或 DSA。细粒度统计和每个优化开关的说明见 [Opt2 设计](read-ftl-stage2-opt2.zh-CN.md)。

## 阶段四的缓存语义

[缓存模型](../src/ftl/cache.c)只保存标签、有效扇区和替换状态。真实数据始终由 CPU 或 DSA 按原 LBA 与 PRP 搬运。缓存命中仍消耗模型 PCIe 带宽。两种缓存独立开关，均需事件引擎。

- `enable_dram_cache=1` 打开数据缓存。默认 `dram_cache_capacity_mb=1024` MiB、`dram_cache_line_bytes=4096`、`dram_cache_ways=8`、`dram_cache_hit_ns=100`。行大小必须为 512 B 的倍数且整除逻辑页。全命中绕过 L2P 和 NAND，部分命中只对缺失部分继续查映射，完成时等待两条路径。
- `dram_cache_fill_policy` 可选 `sector`、`logical_page`、`physical_page`，分别填充缺失扇区、整个逻辑页、整个物理页。先按策略扩展，再按 NAND 最小输出粒度计算 Channel 占用。额外对齐的字节不会自动加入有效扇区。物理页填充会按布局反查每个逻辑子页。填充完成前不可命中。
- `enable_dram_fill_merge=1` 需要数据缓存。若同一 LPN 已有填充覆盖本次全部缺失扇区，则直接等待该填充。不能完整覆盖时仍走映射与介质路径。
- `enable_l2p_cache=1` 需要实际查表映射，建议明确设置 `mapping_mode=table`。默认 `l2p_cache_capacity_kb=4096` KiB、`l2p_cache_line_bytes=4096`、`l2p_cache_ways=8`。每个表项 8 B，行大小为 8 B 的倍数且不超过 1 MiB。命中默认增加 `l2p_cache_hit_ns=50`。仅支持 `l2p_miss_model=fixed`，每次未命中增加 `l2p_cache_miss_penalty_ns=4000`，不额外发起 NAND 映射页读。并发访问未填充行时各自计罚时。
- `dram_cache_policy` 和 `l2p_cache_policy` 独立支持 `lru`（默认）、`fifo`、`random`（固定初始种子 42）。组相联路数为 1 至 64，容量必须能整除每组字节数。
- 打开 `enable_dram_timing` 至少需要一种缓存。命中时用 DRAM 传输时间和读延迟替代固定命中项，填充增加传输时间和写延迟，映射未命中的固定罚时仍保留。默认 `dram_read_latency_ns=80`、`dram_write_latency_ns=80`、`dram_bandwidth_bytes_per_sec=51200000000`。再打开 `enable_dram_contention` 时，两种缓存的传输共享一条串行总线，固定延迟不占用总线。
- `ftl_metadata_backend=system_ram` 为默认值。`reserved_memory` 使用 4 GiB 控制器区中所有 SQ 暂存区之后按页对齐的空闲空间，存放事件池、缓存标签、可选反向表和静态 L2P。会写入这段控制器空间。静态 L2P 在初始化时先分配再迁移。不会为 1 GiB 模拟容量分配 1 GiB 实际数据。空间不足时加载失败，不覆盖 SQ 或后备数据。

## 验证与统计

本地无需内核、GPU 或 DSA，可用 C 编译器运行实际模型和命令适配测试。

```bash
python3 -B -m unittest discover -s tests -p 'test_read_ftl.py' -v
python3 -B -m unittest discover -s tests -v
```

[回放测试](../tests/event_ftl_test.c)使用固定时间戳。示例带宽下的 512 B 冷读为 500 + 4000 + 250 + 8 = 4758 ns。两次同 LUN、不同物理页的同时冷读，双槽下第二条关闭流水线时为 9008 ns，打开后为 8758 ns。以上均不含映射缓存、DRAM 缓存和命令传输。

服务器使用阶段一已验证的 `KERNELDIR`、`IDXD_INCLUDE` 和本机配置。s6 此前的单 DSA 配置为 `dsa_wq_sizes=2,30`、`num_dma_descs_per_worker=30`、`dma_batch_size=32`，四组总深度 128。仓库示例的 2,32 会超过该卡的上限。**继承的 preload=pattern 每次加载都会覆盖 valid_bytes 指定的数据，0 表示整个 Namespace**。保留现有数据时使用 `preload=existing`，并先确认数据已准备好。

下面假设已生成配置、旧模块已安全卸载、虚拟盘未被使用，BaM 和 libnvm 已按阶段一准备完毕。构建脚本会安装模块。第一次先试 `event.conf`，再分别重载 `stage2.conf`、`both.conf` 和 `combined.conf`。

```bash
bash scripts/build.sh -i results/ablation-01/event.conf --clean
bash scripts/load.sh -i results/ablation-01/event.conf
cat /proc/swarmio/read_ftl
python3 s6_bam_readftl.py check --require-dsa
python3 s6_bam_readftl.py bind --require-dsa
python3 s6_bam_readftl.py smoke --require-dsa
python3 s6_bam_readftl.py hot --require-dsa
cat /proc/swarmio/read_ftl
```

随机读可用 `--working-mib` 指定工作集上限，默认 128 MiB，仍受有效前缀限制。`hot` 读取单个块。每轮结果保存在 `results/readftl-s6/` 下。建议在请求停止后比较 `/proc/swarmio/read_ftl` 的差值。控制器复位会清空累计统计，运行中的多行快照不保证对应同一时刻。

- 排空后检查 `submitted = completed = host_reads` 且 `pending = active = 0`。`completed` 表示已发布目标时间，实际 CQE 可更晚。`retries` 统计事件池不足的重试，`late_admissions` 统计到达过晚的请求。
- `groups = array_reads + hits + inflight`。这里的 hits 是 Page Buffer 命中。`batch_merges`、`pending_merges`、`output_merges` 分开计数。`bypasses` 包含跨批的 `backfills`，`pipeline_reads` 和 `overlap_ns` 分别记录流水线发射次数和实际重叠时间。
- `data_hits`、`data_misses` 按访问的缓存行计数，部分命中行计一次 miss。`fill_bytes` 为填充量，`map_penalty_ns` 为映射罚时之和。`dram_wait_ns` 和 `dram_busy_ns` 分别记录总线等待和传输时间。`metadata_bytes` 为引擎分配区大小，使用系统内存时另计外部静态 L2P。
- 完全命中数据缓存时，`channel_bytes` 和 `array_reads` 的增量可为 0。整页填充会放大 `channel_bytes`，不会改变 `host_bytes`。`ref_bytes` 行仍是阶段一参考值。事件模式用 `model_latency_ns / host_reads` 或采样直方图分析模型时间，Dispatcher 原有的目标时间计数不再更新，`schedule_batch` 只包含前端校验和到达时间记录。


### 优化诊断指标

- `(issue_checks + ready_checks + gap_checks) / completed` 统计每条已完成请求平均检查的发射候选、输出候选和回填约束数。它不包括队列插入或堆维护。
- `assisted_runs / channel_runs` 表示其他 Worker 代为仲裁的比例，同一时间戳只有一个 Channel 要处理时无需协助。
- `pressure_stops` 记录从正常派发转为暂停的次数。暂停时跳过的 SQ 不计入 `retries`，请结合吞吐和 `peak_pending` 判断实际效果。
- `admission_delay_ns / late_admissions` 是迟到请求的平均补偿时间。若未迟到则跳过计算。`max_admission_delay_ns` 给出最大值。补偿量是模型时钟超过到达时间加控制器开销的差值。
- `advance_calls` 是实际获得时钟锁的推进次数。打开运行计时后，`advance_ns` 记录累计推进墙钟耗时，含空轮询和等待，`detach_ns` 是其中获取接纳锁并摘取输入的时间，`max_advance_ns` 为单轮峰值。峰值以最近一次复位为起点，不能对两次快照做差。运行计时不参与 NAND、缓存或 PCIe 建模。
