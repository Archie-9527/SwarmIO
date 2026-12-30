# 只读 FTL 阶段二 Opt2：事件引擎细粒度优化

Opt2 分支 `v2-readftl-stage2-opt2` 基于 `e878e23`。它保留原有 Global 事件引擎和全部 Stage1/Stage2/Stage4 功能，新增可独立关闭的统计、快速路径、批量 LOOKUP、Channel 独立状态、静态 Worker 分区、保守时间窗口和有序 PCIe 批量发布。暂不实现 Stage3。

后续在 `1df5e3c` 上继续的完成流、有序归并、原子消减和接纳路径优化见 [Opt3 设计与参数](read-ftl-stage2-opt3.zh-CN.md)。Opt2 的 `shared_sort` 仍是 Opt3 的对照路径。

## 语义边界

- `ftl_timing_engine=legacy` 继续使用 Stage1 的整批模型。
- `ftl_timing_engine=event_driven` 且 `event_engine=global` 是原事件引擎，默认行为不变。
- `event_engine=channel_local` 为每个 Channel 分离模拟时钟、最小堆、物理页索引、LUN/Register 状态、候选队列和本地释放链表。它只支持关闭 Stage4 数据缓存、填充合并、映射缓存和 DRAM 计时的配置；否则在 `rftl_event_init()` 明确返回 `-EINVAL`。静态 L2P 表仍可只读，但不会走 L2P 缓存路径。
- 快速路径只对已验证的 512 B、单逻辑页、无数据缓存和无映射缓存请求生效。仍保留 READ 状态检查、同批合并、等待队列、Page Buffer、回填、Page Buffer 槽位 pin 和 PCIe 语义。快速路径只把 PPA 计算和缓存分支提前/简化，不删除 LOOKUP 事件。
- `enable_event_batch` 把 LOOKUP 事件放入按（模拟时间、插入序号）排序的独立链表；非 LOOKUP 事件仍在最小堆中。每个时间戳先处理非 LOOKUP，再处理 LOOKUP，严格保留原 `event_before()` 的优先级和顺序。逻辑 LOOKUP 计数不变，`lookup_heap_saved` 记录省去的堆 push/pop 次数。
- 所有优化都不改 NAND 参数、Channel/PCIe 带宽、请求数、到达时间、目标时间公式或事件等待条件。

## 开关与参数

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `event_engine` | `global` | `global` 保持原实现；`channel_local` 启用独立 Channel 状态 |
| `event_channel_assignment` | `static` | 仅支持 `static`；动态迁移未实现 |
| `event_workers` | `0` | `0` 使用服务单元实际 Worker 总数；非零必须不超过实际 Worker 数，硬上限 64 |
| `enable_single_page_fastpath` | `0` | 512 B 单页快速路径 |
| `enable_event_batch` | `0` | LOOKUP 批量排序和独立链表 |
| `event_batch_size` | `128` | Global 轮询一次最多推进的完整时间戳数；也是批量消融的预算参数 |
| `enable_pcie_batch` | `0` | 有序 PCIe 批量发布 |
| `event_pcie_batch_size` | `32` | 每次 PCIe 批量发布最多处理的 host 请求数 |
| `event_profile` | `0` | 细分阶段计时；不改变模型 |
| `event_measure_runtime` | `0` | 原有整体推进计时，与 `event_profile` 独立 |

这些参数都进入模块加载 white list、`/proc/swarmio/read_ftl`、配置样例和消融生成器。旧配置缺少新字段时使用默认值，行为仍是 Global 事件引擎。

`event_parallel_channels` 只对 Global 引擎生效。`channel_local` 中固定 Worker 是唯一所有者，协助仲裁开关不再使用；仍然可以用 `--serial-channels` 跑全局对照。

## 细粒度统计

`event_profile=1` 时记录以下可关闭的阶段累计时间和调用次数。时间只用于 profiling，不参与模型时延：

- `profile_admit_*`：取接纳锁、摘输入、创建片段、映射/快速路径处理和批量 LOOKUP 合并。
- `profile_heap_push_*`、`profile_heap_pop_*`：Global 堆操作；Channel-local 模式统计每个 Channel 的堆。
- `profile_transition_*`：事件状态机转换。内部可能包含嵌套的 heap 操作，不能和 heap 时间直接相加。
- `profile_arbitrate_*`、`profile_commit_*`：Channel 仲裁及把定时事件提交到时钟。
- `profile_publish_*`：持 PCIe 锁、按顺序计算 target 并发布。
- `profile_release_*`：归还 host 槽和片段额度。
- `profile_wait_*`、`profile_merge_*`：Channel-local 模式等待静态所有者完成共同窗口，以及归并完成记录。只在该模式有值。

同时提供：

- `timestamps`、`budget_exhausted`：推进了多少个完整时间戳，以及轮询预算是否耗尽。Global 统计全局时间戳；Channel-local 汇总各 Channel 处理的时间戳，二者定义不同。
- `max_heap_depth`、`max_lookup_depth`：堆或批量 LOOKUP 链表的观测峰值。
- `lookup_batches`、`lookup_batch_items`、`lookup_heap_saved`：批量 LOOKUP 的批次、处理项和节省的物理堆操作数。
- `fastpath_reads`、`fastpath_lookups`：快速路径接纳的请求数和实际走快速 LOOKUP 的片段数。请求被合并或等待时这两个数可以不同。
- `local_windows`、`local_worker_polls`：独立 Channel 模式的推进窗口数和 Worker 轮询次数。
- `pcie_batches`、`pcie_hosts`、`pcie_max_batch`：按实际批量大小统计的 PCIe 发布组数、host 数和最大组大小。关闭批量时每 host 计一组。

`event_profile=0` 时热路径不调用读钟计时宏，上述新增 profile 字段保持 0；原有 `event_measure_runtime` 仍独立控制 `advance_ns` 等字段。

## 512 B 快速路径

快速路径在接纳阶段判断：请求已通过 `rftl_validate()`、字节数为 512、恰好落在一个逻辑页片段内、数据缓存和 L2P 缓存均关闭。接纳时计算并缓存 PPA；LOOKUP 转换直接进入 `enqueue_page()`，不再重新计算映射或检查缓存的通用分支。原 LOOKUP 事件仍按原时间、原优先级进入事件队列，因此同时间戳的非 LOOKUP 事件、同页合并和等待队列顺序不变。

快速路径没有跳过 `read_status()`、范围/未写检查、同批/在途/输出合并、Page Buffer pin、跨批回填和 PCIe 目标发布。开启和关闭的逐请求对照由离线回放和专项测试覆盖。

## 批量 LOOKUP 与时间戳预算

打开 `enable_event_batch` 后：

1. 接纳片段时把 LOOKUP 放入目标时钟的待排序链表；同一批插入保留插入序号。
2. 一次接纳结束后做稳定链表归并排序，再与已有 LOOKUP 链表按（`when`, `order`）归并，避免逐条堆插入。
3. 推进每个完整时间戳时，先处理最小堆中的非 LOOKUP 事件，再处理 LOOKUP；随后仲裁 Channel。
4. 逻辑 LOOKUP 事件、合并计数、目标时间和 `events` 不因批量路径改变；新增计数单独报告物理堆操作节省。

`rftl_poll()` 的 Global 追赶预算改为 `event_batch_size`，默认仍是 128 个完整时间戳。`rftl_advance()` 仍可一次推进完整轨迹。发生在同一时间戳的事件不会被拆开，Worker 的 DMA 回收和 CQ 不需要等待所有历史事件。

## 独立 Channel 状态

`channel_local` 把以下状态放到 Channel 所有者下：

- 每 Channel 的 `event_clock`：最小堆、当前模拟时间、插入序号、待排序 LOOKUP 链表。
- 每 Channel 的物理页 hash 桶。物理 key 永远满足 `key % num_channels = channel`，因此桶索引按 Channel 取模分区，不会跨所有者共享链表；池大小不必整除 Channel 数。
- 每 Channel 的 LUN 状态、Register 槽位、候选队列、Channel delta 和本地释放 job 链表。

接纳仍然在全局 clock lock 下取输入、创建 host/job 并按 PPA 路由到目标 Channel。每个 host 的全部片段额度在接纳前预留；失败时 SQ 不前移，target 不置位。

静态映射为：

```text
owner(channel) = channel * event_workers / num_channels
```

该公式支持 Channel 数不能被 Worker 数整除的情况。8 Channel、4 Worker 得到 `0,0,1,1,2,2,3,3`；5 Channel、4 Worker 得到 `0,0,1,2,3`。`/proc/swarmio/read_ftl` 输出 `channel_owners=` 供核对。Worker 使用全局索引 `disp_id * workers_per_service_unit + worker_id`，不是服务单元内的 `worker->id`。

## 保守时间窗口与有序完成

多 Worker 模式中，任意 Worker 先在 `local_lock` 下声明独占协调者，再在 `clock_lock` 下接纳输入并关闭一个共同窗口 `window_time=now`：

1. 所有静态所有者只处理自己 Channel 中不晚于窗口边界的事件。每个时间戳内仍是完整事件处理、仲裁、提交。
2. 每个所有者在 `local_lock` 下标记 `worker_generation`，协调者用 `window_pending` 判断窗口结束。**等待期间不持 `clock_lock` 或 `local_lock`**，只做可抢占的 `cond_resched()`；避免在自旋锁内等待其他 Worker。
3. 没有本地 DMA 的 Worker 仍会在本地队列为空时调用 `rftl_poll_worker()`，否则它可能永远不参与自己的 Channel 窗口。`swarmio_proc_io()` 的空队列早退已修正。
4. 窗口完成后，协调者在 `clock_lock` 下归并完成记录、发布 PCIe、归还额度、清空窗口标志。`rftl_event_snapshot()` 在 Channel-local 模式等待窗口/协调者结束后再读取，避免看到半提交状态。
5. 没有待处理输入、没有到期事件时，Worker 不创建空窗口。窗口取消和 `rftl_event_reset()` 的前提是生产者和 Worker 已排空/停止，符合原有生命周期约束。

### 完成顺序等价

Global 引擎中，`finish_fragments()` 在 OUTPUT_DONE 转换时按 peer 链表释放 host。相同完成时刻的顺序由该主 OUTPUT_DONE 事件的全局创建顺序决定：

`(ready, output generation time, channel, peer-chain position)`

Channel-local 每个所有者只产生片段的本地完成信息，不直接写共享 host completion；所有 host 完成记录在 `completion_lock` 下收集，记录：

- host 的最终 `ready`：取所有片段事件的最大（时间、generation time、channel）。
- 主 OUTPUT_DONE 事件的 generation time 和 Channel。
- peer 链位置：只在该事件内确定 host 的 peers 顺序，和原 `finish_fragments()` 的释放顺序一致。

协调者对一个窗口的记录按上述四元组排序，再逐时间戳调用原 PCIe 发布递推。这样不会因为 Channel 所有者实际运行的墙钟顺序不同而改变同刻目标时间顺序。测试用混合 backfill、pending/output merge、流水线、命令耗时、同页复用和多片段 host 覆盖了这一等价性。

`pending`/`active` 的当前值是全局原子计数，结束时仍必须为 0。分区模式各 Channel 在各自时间戳提交 pending/active，因此观测到的 `peak_pending`/`peak_active` 峰值可能低于 Global 在“全部进入仲裁后统一提交”时的峰值；它们是执行统计，不是请求 deadline。逐请求目标、合并数、检查和 PCIe 总时间保持等价。离线回放特意只屏蔽这两个 aggregate peak，其余字段逐字节比较。

## PCIe 有序批量发布

`publish()` 原本已经在一个锁内按 `done` 链表顺序递推。`enable_pcie_batch=1` 按 `event_pcie_batch_size` 分组处理这些 host，但始终逐 host 执行：

```text
start  = max(host_ready, pcie_free)
target = start + ceil(host_bytes * 1e9 / pcie_bytes_per_sec)
pcie_free = target
```

禁止把一组请求赋同一个 target，也不允许批量改变 host 顺序。关闭批量时每 host 仍按原递推发布；打开时只减少锁/统计分组开销。`pcie_batches`、`pcie_max_batch` 可用于验证分组大小。

## 测试与本地结果

```bash
python3 -B -m unittest discover -s tests -p 'test_read_ftl.py' -v
python3 -B -m unittest discover -s tests -p 'test_stability.py' -v
python3 -B scripts/check_event_replay.py --repeat 3
python3 -B -m unittest discover -s tests -v
git diff --check
```

`tests/event_opt2_test.c` 覆盖：

- 快速路径开关、批量 LOOKUP 开关、PCIe 批量开关的逐请求目标与核心计数对照；
- `event_batch_size` 的轮询预算和 `budget_exhausted`；
- `event_profile` 各阶段计数、关闭后零开销；
- 独立 Channel 单线程与 Global 的混合轨迹等价；
- 5 Channel、4 Worker 静态分区的并发逐请求等价；
- 并发自由提交、重试、额度归还、排空和 reset 后的状态清理。

`scripts/check_event_replay.py` 现在同时导出 `ff84ab5` 和 `e878e23`，显式给新版本传入快速路径、批量、PCIe、Channel-local 以及组合编译开关，并比较：

- `ff84ab5` 与默认 Global Opt2；
- `e878e23` 与默认 Global Opt2；
- `e878e23` 与各 Global 单项/组合开关；
- 关闭缓存反馈的 `e878e23` 与各 Channel-local 单项/组合开关。

脚本输出所选模式、每条请求的目标时间对照、快速路径/批量路径命中计数和最大 LOOKUP 深度。Channel-local 对照只屏蔽 aggregate pending/active 峰值，其他历史和通道计数继续严格比较。回放不含内核、GPU、DSA 或真实到达竞争。

本地用户态回放目前是可重复的正确性验证，不是服务器性能结论。服务器硬件测试、正式吞吐、负载竞争和最终结果由用户执行。

## s6 服务器脚本

仓库新增 `s6-opt2/`：

```bash
bash s6-opt2/setup.sh build
python3 -B s6-opt2/go.py plan
python3 -B s6-opt2/go.py test
sudo python3 -B s6-opt2/go.py load local4 --serial-channels --measure-runtime
sudo python3 -B s6-opt2/go.py bind
sudo python3 -B s6-opt2/go.py bench --threads 4096 --reqs 16
```

脚本从当前分支 `HEAD` 用 `git archive` 导出源码，构建后记录实际提交、模块哈希和 BaM 哈希；不直接编译可能含实验配置的工作树。加载前核对 DSA、预留内存和内核参数，加载后回读全部参数。`s6-opt2` 的 profile 与 `scripts/read_ftl_ablation.py` 保持一致，包括 `fastpath`、`event_batch`、`pcie_batch`、`local1`、`local4`、`local4_stage2`、`local4_fastpath`、`local4_batch`、`local4_pcie_batch` 和 `local4_all`。旧 `s6-opt/` 仍固定 `e878e23`，不能直接用来测试新分支。

诊断时可给 `load` 增加 `--profile-events`，独立打开 `event_profile=1`；它和 `--measure-runtime` 都会引入读钟开销，不能用于正式吞吐数字。Channel-local 的 `detach_ns` 保持 0，应重点比较 `profile_admit_ns`、`profile_transition_ns`、`profile_arbitrate_ns`、`profile_merge_ns`、`profile_wait_ns` 及对应调用次数。

## 限制与后续

- 不修改 NAND 参数、不减少事件、不改到达时间、不把目标时间写成统一值。
- Channel-local 暂不支持 Stage4 缓存反馈；需要的组合仍走 Global 引擎。
- 不做动态 Channel 迁移、不做 Stage3 Multi-plane Read。
- Worker 空闲时仍需轮询共同推进协议；这不是通用动态负载均衡器。
- 服务器上预计的收益取决于队列、缓存、DMA 和真实到达竞争。先按单项消融，再叠加，并保留串行/并行和计时/无计时对照。
