# Read-FTL Stage2 Opt4 实现说明

## 1. 基线与分支

- 真实仓库：`~/SwarmIO`
- 分支：`v2-readftl-stage2-opt4`
- 基准：`ad8f5a8ca2f1d72b3eda8fe0d3515fe2d12b8582`
- 目标：先保证时序、合并、PCIe 递推、Worker 槽与 DMA/CQ 生命周期不变，再拆分入口与 owner 工作；不实现 Stage3、动态迁移或跨窗口并行。
- 保护边界：创建分支时只切换到基准提交，没有更新或重置 `bam` 子模块、没有清理未跟踪文件、没有写服务器、驱动或 BaM。

## 2. 新增开关和默认状态

|参数|默认|约束|
|---|---:|---|
|`enable_owner_lookup_flush`|0|需要 `event_driven + channel_local + enable_event_batch=1`|
|`enable_direct_channel_dispatch`|0|需要 `channel_local + event_batch + owner_lookup_flush`，并需要 `num_service_units` 个 Dispatcher 拓扑|
|`enable_dedicated_nand_workers`|0|需要 `channel_local`；`nand_workers` 为 1..min(64,num_channels)|
|`nand_workers`|0|仅在独立 NAND owner 时非零；所有者数等于 `event_workers`(0 或显式相同值)|
|`enable_dedicated_coordinator`|0|可独立于独立 N/与独立 N 组合；需要显式 `coordinator_cpu`|
|`dispatcher_cpus`、`dma_worker_cpus`|空|同时提供时覆盖原 D/W 绑定；数量分别等于 Dispatcher 数和 DMA Worker 数|
|`nand_worker_cpus`|空|仅在独立 N 时提供，核数等于 `nand_workers`|
|`coordinator_cpu`|-1|仅独立 C 时提供；关闭时必须为 -1|
|`direct_batch_size`|1|1 至 32，s6 直投默认 32，1 走单条提交|
|`coordinator_batch_limit`|768|1 至 65536，独立协调者主动凑批的目标上限|
|`coordinator_max_wait_ns`|100000|从首次观察待处理输入开始，0 表示不主动等待|
|`event_active_poll`|0|s6 使用独立 N 或 C 时默认 1|

表内为内核默认值，s6-opt4/go.py 和 17 核示例显式启用批量提交和活跃轮询。P0 并发安全修复始终保留，不因消融而恢复无锁读日历。channel_local 继续拒绝 Stage4 数据/映射缓存、填充合并、DRAM 时延或争用。非法组合返回 `-EINVAL`，不静默降级。

`event_workers` 保留“实际事件所有者数”的旧语义，并额外回读 `event_workers_requested`。独立 N 时 `event_workers` 可以请求 0 或与 `nand_workers` 相同；内核实现在 `rftl_init_namespace` 中决定生效值，事件引擎再次校验。

## 3. P0：空闲轮询并发安全

变更：`src/ftl/event.c`、`tests/event_opt2_test.c`。

- 删除 `generation_fast_poll` 中未持有 `clock_lock` 就对 `heap[1]`、LOOKUP 头和 pending 链解引用的检查。
- 快速路径只在标量状态可判定时提前返回；需要判断到期时短暂获取 `clock_lock` 后再检查堆，避免读取正在开窗或入堆的日历。
- `local_worker_polls` 改为每所有者私有计数并按 cache line 步长隔离，快照归并；不再在每轮共享 cache line 上做原子自增或共享递增。
- 新增并发回归：4 个真实轮询线程、持续提交与开窗竞争；新增计数快照/复位断言。
- 测试：11 项 Read-FTL 测试、7 项稳定性测试通过。

回退：只能整体回退本阶段并恢复旧代码；不建议单独关闭，以免重新暴露无锁读法。

## 4. P1：所有者整理 LOOKUP

变更：`src/ftl/event.c`、`src/ftl/event.h`、`src/ftl/read_ftl.c`、`configs/read-ftl.conf`、`scripts/load.sh`、`scripts/read_ftl_ablation.py`、`tests/event_opt2_test.c`、`tests/test_read_ftl.py`。

- 将 `flush_lookup_batch` 从协调者入口移到 Channel 所有者的 `local_process_channel` 开头。
- 单线程/单所有者路径仍处理待整理 LOOKUP；窗口和空闲检测把 pending 头的时间算入到期条件。
- 新增 `lookup_owner_flushes` 统计。
- 测试覆盖原路径、单线程路径、待处理 LOOKUP 自身触发下一窗口，以及 4 个并发所有者的固定输入对照。
- 原 `incoming` 接纳和原 `admit` 保留；本开关默认关闭。

回退：设置 `enable_owner_lookup_flush=0`；保留 `enable_event_batch` 等原开关。分支级回退为回退 P1 提交。

## 5. P2：Dispatcher 直投通道队列

变更：`src/ftl/event.c`、`src/ftl/event.h`、`src/ftl/read_ftl.c`、`configs/read-ftl.conf`、`scripts/load.sh`、`scripts/read_ftl_ablation.py`、`tests/event_opt2_test.c`、`tests/test_read_ftl.py`。

实现：

- 每个 Dispatcher × Channel 一条有界 SPSC 环，容量 64；总队列数为 `num_service_units × num_channels`。
- 提交者在短提交锁下校验完整请求资源和所有目标队列空间；锁内不推进 SQ、不整批复制、不清零 job、不排序。
- 每个请求先取得稳定 host、全部 job、片段额度及目标队列空间。任一环满仅阻塞当前 SQ 的未提交后缀，并提示协调者尽快消费。全局额度不足时保留原全局背压。关窗时同步归还 job 和额度。
- 协调者在提交锁下保存每条环的 tail 和上一轮水位。所有者连续消费截面内的片段，归并键采用 (when, 全局片段提交序号)。同一请求的所有片段连续编号。启用 lookup_ordered_append 时按已有单调段归并，保留残批逆序和历史 LOOKUP 的排序规则。
- 所有者独占：从队列取出片段、初始化 `event_job`、计算 `when`、把 host 的不可变请求键复制到描述符，避免完成 union 改写造成竞态；再进入该 Channel 的 LOOKUP 整理、heap 与日历。协调者不再逐 host 遍历 incoming 做接纳。
- 保留原到达时间、控制器/映射时延、同批合并键、epoch 屏障、单片段 fast 标记、Worker 槽 target 发布、PCIe 串行递推和 private_merge 完成键。
- 新增直投统计：提交请求/片段、所有者消费、队列满/重试、当前/峰值占用、队列容量与 Dispatcher 数。

批量提交及适用范围

- 固定 Worker、聚合取 SQE、聚合定时且未编入 profile_req 的路径可以将同一 SQ 的连续 512 B 有效读合成一个提交前缀。地址查表和 Worker 槽准备在锁外执行，按成功前缀推进 SQ head 和 Worker tail。提交锁仍保护全局额度、host、job、描述符和队尾。其他命令保持逐条派发。direct_commits 按非空前缀计数，direct_requests 按成功主机请求计数。
- 第一版直投保持保守单窗口协议，没有跨窗口重叠、动态迁移或跨窗口并行。

验证：

- 固定输入逐请求控制路径对照：包含热点、逆序到达、跨页、未对齐 128 KiB 最大读（33 片）、混合 512 B/4 KiB/8 KiB 命令；target、host、通道统计、PCIe 时延与合并计数对齐。
- 4 个真实并发生产者线程 + 4 个所有者，混合热点/跨页/最大读/队列背压；无丢失、无重复、最终 `submitted=completed=host_reads`、队列和额度归零。
- 队列满/恢复、暂停后复位、复位后重新提交、配置反例测试。
- 测试：完整 Read-FTL、稳定性套件通过。

回退：`enable_direct_channel_dispatch=0` 即回到 P1 owner flush；再关闭 owner flush 回到原路径。关闭直投不改变 P0 修复。

## 6. P3：独立 NAND owner 与协调线程

变更：`src/ftl/event.c`、`src/ftl/event.h`、`src/main.c`、`src/worker.c`、`src/worker.h`、`src/dispatcher.c`、`src/dispatcher.h`（未改接口）、`src/common.h`、`nvmev/nvme_vdev.h`、`nvmev/nvme_vdev.c`、`configs/read-ftl.conf`、`configs/read-ftl-opt4-4d4w8n1c.conf`、`scripts/load.sh`、`scripts/read_ftl_ablation.py`、`tests/event_opt2_test.c`、`tests/test_read_ftl.py`、`s6-opt4/**`。

实现要点：

- 事件模型新增 `rftl_nand_poll_worker`、`rftl_coordinator_poll`、角色查询接口。
- 独立 N 时 DMA Worker 不再推进 local 日历，只保留 DMA/CQ 处理；N 线程使用 `nand_workers` 个静态所有者。
- 独立 C 时由 C 线程独占开窗/封窗/完成归并/PCIe 发布；所有者只参与窗口，单所有者也不能绕过 C 的 solo 快路径。关闭 C 时仍由所有者兼任协调者。
- 协调者遇到到期事件、队列满或全局背压时立即尝试开窗。其余情况下，批量目标受池容量 3/8、直投可用队列容量 3/4 和 coordinator_batch_limit 限制。等待从首次观测非空开始，后续新增请求不延长截止时间。调度抖动会影响真实开窗时刻。
- event_active_poll 开启时，有排队工作或窗口正在执行的独立线程用 cpu_relax 和 cond_resched 轮询。空闲或关闭该选项时沿用 usleep_range(1,2)。此项会增加活跃期间的 CPU 占用。
- 四种 N/C 组合都在事件模型中验证；单所有者 + 独立 C 单独验证。
- 内核线程创建在事件池和拓扑初始化之后、开始处理请求之前完成；第 k 个 N 或 C 创建失败会逆序 `kthread_stop` 已创建者并清理数组/指针。
- 绑定 N 使用 `nand_worker_cpus`，C 使用 `coordinator_cpu`，D/W 使用显式列表或旧 `cpus`；显式列表数量、在线情况和互斥由 main 校验，N/C 角色要求由 read_ftl 初始化校验。
- 暂停/复位沿用 quiesce、开窗排空、stop 屏障：暂停确认数加入 N/C 线程数；线程循环可被 `stop_flag` 和 `kthread_should_stop` 打断；正常卸载在 FTL 销毁前停止新角色线程。普通暂停/复位在 quiesce 后不再开新窗口，只让已开窗口确认；正常卸载/fault 通过独立 drain 标志允许为已提交的直投/未来事件继续开窗并排空，同时新接纳始终被阻止。
- `/proc/swarmio/read_ftl` 新增请求/生效 `event_workers`、角色线程数、`role_cpu_map`、`event_owner_cpus` 和角色统计；模块参数回读覆盖 D/W/N/C CPU 列表。
- DSA 资源约束保持不变：N/C 线程不申请 WQ/描述符，SU/WQ 校验仍走原 `__validate_dsa_params`；8 N 是静态事件 owner，不等同于额外 DSA WQ。

未在开发机验证的部分：

- 本机为 macOS，未编译 Linux 模块，也未实际创建内核线程、绑核、暂停、卸载或服务器加载。内核代码路径需要用户在 s6 普通用户构建后执行真实加载/卸载验证。
- 线程创建第 k 个失败的专门故障注入未在内核环境运行；事件模型覆盖了角色组合和停止/复位统计，但内核 `kthread_create` 失败分支只能通过代码审查和服务器故障注入后续验证。

回退：关闭 `enable_dedicated_nand_workers` 和 `enable_dedicated_coordinator`，`nand_workers=0`、`coordinator_cpu=-1` 并清空 N CPU 列表；关闭后回到 W 所有者的原协议。分支级回退为回退 P3 提交。

## 7. 诊断覆盖与未完成项

已提供：

- 协调者新增 `coordinator_pressure_opens`、`coordinator_timeout_opens` 和 `coordinator_hold_ns`。最后一项累加从首次观察后决定等待到开窗前的时间，包含调度等待，可能与各 Dispatcher 执行重叠。
- D/直投：`direct_prepare_ns`、`direct_lock_wait_ns`、`direct_hold_ns`、调用次数、提交批次/请求/片段、队列满与重试、当前/峰值队列占用。计时仅在 `event_profile=1` 时采样，关闭时不读这段时钟。
- N/LOOKUP：所有者 flush 次数；LOOKUP 三类路径 `lookup_direct_*`、`lookup_merge_only_*`、`lookup_sort_then_merge_*` 的批次数和条目数；现有 heap/阶段计时保留。
- C/窗口：窗口数、每窗口完成 I/O 累计/最大值、等待/归并/发布/回收的现有 profile 计数、窗口开始偏斜和最慢所有者跨度。
- W：保留原 Worker 的 DMA/CQ、target 等待和阶段采样；没有为 Opt4 改变这些硬件路径的计时语义。

未完整覆盖、不能当作已验收的项：

- D 还没有“每批提交长度直方图、锁等待/持锁的逐窗口最大值、背压原因细分与持续时长”；目前只有累计准备/等待/持锁时间、提交/重试/队列满计数和峰值占用。
- N 还没有“每代号每所有者输入条数、每窗口工作时长、空窗数、通道偏斜分布”的逐窗口记录；只有所有者跨度和现有逐 Channel 统计。
- W 的“DMA 在途、等待 target、CQ 重试”逐项累计没有新增专门的 Opt4 计数器；沿用原 Worker/DSA 生命周期和原 profile 路径。
- 这些缺口不影响本版本的功能对照与开关有效性，但正式性能归因前必须补齐或明确使用现有代理指标，不能把多线程累计时间直接相加推算墙钟。

## 8. P4 决策

P4 的两个建议开关没有实现：

- `enable_lookup_run_merge`（自然有序段稳定归并）
- `enable_fused_completion_publish`（完成流归并与发布融合）

原因：任务书要求 P0–P3 通过后按服务器测量决定；开发阶段只有离线模型和交接包历史数据，没有用户执行的同机正式 A/B。当前不使用这两个模块参数，不把未实现项伪装为默认关闭的可用功能。后续 Server 测量若显示窗口合并/发布占主导，再以独立提交加入，保留当前完整排序/归并回退路径。

## 9. 配置、工具与服务器命令

- 普通用户构建：`bash s6-opt4/setup.sh test`、`bash s6-opt4/setup.sh build`。
- 计划（当前单 DSA / NUMA 0 示例，CPU `0-19,40-59` 为 NUMA 0，角色只用物理核 `1-17`）：`python3 -B s6-opt4/go.py plan --num-service-units 4 --workers-per-su 1 --dsa-num-devs 1 --dsa-num-grps-per-dev 4 --dsa-num-wqs-per-grp 2 --dsa-num-engs-per-grp 1 --dsa-wq-sizes 2,30 --dsa-wq-priorities 1,15 --num-dma-descs-per-worker 30 --dma-batch-size 32 --dispatcher-cpus 1-4 --dma-worker-cpus 5-8 --nand-worker-cpus 9-16 --coordinator-cpu 17`。
- 加载、绑定、冒烟、正式测量、诊断和排空的完整可复制命令见 `s6-opt4/README.md`。
- `s6-opt4/go.py` 使用 `git archive HEAD` 构建，独立保存 `load.conf、command.txt、before.txt、after.txt、summary.json、bam.log、kernel.log`，并按普通用户权限落盘。每次正式 bench 前先确认当前 profile 与实际 HEAD。
- 测试读取 `/proc` 时核对请求/生效 owner 数、角色 CPU 映射、直投队列容量和模块参数列表。

## 10. 变更文件/提交回退

按阶段提交：

1. P0：`event.c`、`event_opt2_test.c`。回退只建议整体 revert 并保留安全修复。
2. P1：`event.c/.h`、`read_ftl.c`、配置/脚本/profile、测试。回退可先关闭 `enable_owner_lookup_flush`，或 revert P1。
3. P2：`event.c/.h`、`read_ftl.c`、配置/脚本/profile、测试。回退可关闭 `enable_direct_channel_dispatch`，或 revert P2。
4. P3：`event.c/.h`、`main.c`、`worker.c/.h`、`dispatcher.c`、`common.h`、`nvmev/nvme_vdev.*`、配置/示例/profile、`s6-opt4/**`、测试、文档。回退可关闭独立 N/C 和相关 CPU 参数，或 revert P3。

任何回退都保留 `bam` 子模块指针和用户本地差异，不使用 `git reset --hard` 或 `git clean`。
