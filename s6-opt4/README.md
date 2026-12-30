# SwarmIO Read-FTL Stage2 Opt4（s6，6.8.0-149-generic）

本目录是 `v2-readftl-stage2-opt4` 的独立构建、拓扑校验、加载、冒烟、正式测量和排空入口。它不修改驱动、不写测试数据、不自动绑定设备；所有硬件动作都需要用户显式执行。构建始终使用 `git archive HEAD`，未提交代码不会进入模块。

基准提交固定为 `ad8f5a8ca2f1d72b3eda8fe0d3515fe2d12b8582`。旧 `s6-opt3/` 保留，不被本工具覆盖。当前单 DSA 服务器 NUMA 0 的 CPU 为 `0-19,40-59`，其中 `40-59` 是 `0-19` 的 SMT 同胞。下面固定每物理核只用一次，角色使用 `1-17`，避开 CPU0、18-19 及其同胞 `40-59`；若实测拓扑变化，按 `lscpu -e` 调整。

## 直投调优

直接沿用下文的 `local4_opt4_n8_c` 命令即可。新参数可以追加在 `plan` 或 `load` 后，加载后会从 /proc 回读。每次切换参数前先确保旧实例已经排空并卸载。

|参数|17 核默认值|对照方法|
|---|---:|---|
|`--direct-retry-filter`|1|压力下先检查队首目标环，设为 0 对照。仅用于批量直投|
|`--direct-batch-size`|32|设为 1 使用单条提交。适用于固定 Worker 和连续 512 B 读|
|`--coordinator-batch-limit`|768|设为 1512 比较原先的批量目标。该值不限制实际窗口大小|
|`--coordinator-max-wait-ns`|100000|设为 0 取消主动等待，队列满、全局背压和到期事件始终优先|
|`--event-active-poll`|1|设为 0 恢复独立线程每次轮询后睡眠，开启会消耗更多 CPU|

优先关注 `reads_per_commit` 和 `reads_per_window`。前者接近 1 时检查 SQ 是否有连续有效读以及构建选项。`coordinator_pressure_opens` 统计带背压提示的开窗次数，`coordinator_timeout_opens` 统计等待超时开窗次数。`coordinator_hold_ns` 是主动凑批期间的累计时间，可能与 Dispatcher 的工作重叠。`direct_queue_full` 按失败尝试计数，局部重试可使该值升高。`direct_peak_queue` 与 `window_io_max` 是模块快照峰值。

### 直投重试诊断

建议用相同负载和绑核分别测 `--direct-retry-filter 0` 和 `--direct-retry-filter 1`。每轮先预热再跑三次，比较主读吞吐中位数、迟到率及 `admission_us_per_read`。该指标是按全部读平均的模型水位修正量，不代表 GPU 实际延迟。保留 SQ 初次取回时间。

- `direct_retry_skips` 统计在复制请求和提交锁之前暂缓的 SQ 扫描次数，同一条请求可被重复观察。`direct_queue_full` 只统计进入提交锁后发现空间不足的次数。
- `empty_batch_pct` 是进入提交锁后一个请求都没能提交的批次占比。`prepared_per_accepted` 是批量路径准备的条目数除以实际接受数。
- 诊断轮单独在 load 后追加 `--measure-runtime` 即可。多线程窗口的 `window_open_pct`、`window_owners_pct`、`window_merge_publish_pct`、`window_close_pct` 以 advance_ns 为分母，分别对应开窗、发布窗口至所有者完成且协调者重新取得时钟锁、完成归并与 PCIe 发布、收尾回收四段。凑批在开窗前，单列为 coordinator_hold_ns。正式吞吐比较关闭两项计时。

## 1. 普通用户构建和离线测试

```bash
cd ~/SwarmIO
git status --short --branch
git -c submodule.recurse=false switch --no-recurse-submodules v2-readftl-stage2-opt4
bash s6-opt4/setup.sh test
bash s6-opt4/setup.sh build
```

`test` 在 `git archive HEAD` 的临时副本中运行 `test_read_ftl.py` 和稳定性相关入口；`build` 先跑同一快照测试，再编译模块，并用 `modinfo` 核对 Opt2/Opt3/Opt4 参数及角色 CPU 参数是否导出。编译不使用 sudo。

## 2. 先读真实拓扑，再 plan

以下只读命令不绑定设备：

```bash
uname -r
cat /proc/cmdline
lscpu -e=CPU,CORE,SOCKET,NODE,ONLINE
numactl --hardware
nvidia-smi topo -m
accel-config list -i
```

确认每个角色列表核数正确、在线、互斥；优先选择靠近 GPU、DSA 与预留区的物理核并记录 NUMA 分布。不要把 SMT 同胞同时分给实时角色。`plan` 会校验在线 CPU、D/W/N/C 互斥、每台 DSA 的组/WQ/引擎容量、Worker WQ 描述符容量和配置合法性。

以 4 Dispatcher + 4 DMA Worker + 8 独立 NAND owner + 1 协调线程为例：

```bash
python3 -B s6-opt4/go.py plan \
  --num-service-units 4 --workers-per-su 1 \
  --dsa-num-devs 1 --dsa-num-grps-per-dev 4 \
  --dsa-num-wqs-per-grp 2 --dsa-num-engs-per-grp 1 \
  --dsa-wq-sizes 2,30 --dsa-wq-priorities 1,15 \
  --num-dma-descs-per-worker 30 --dma-batch-size 32 \
  --dispatcher-cpus 1-4 --dma-worker-cpus 5-8 \
  --nand-worker-cpus 9-16 --coordinator-cpu 17
```

4D + 4W + 4N + 1C 只需把 `--nand-worker-cpus` 改成 `9-12`、`--coordinator-cpu 13`；D/W 仍是 `1-4`/`5-8`。

`plan` 逐 profile 打印 `roles=D+W+N+C`、CPU 列表、DSA 设备数、每组 WQ/优先级、每设备总深度、句柄/池/有效区、直投队列数和回读键。没有提供某 profile 必需的 CPU 列表时，该行打印 `NEEDS_TOPOLOGY` 并继续检查其他 profile，不会操作设备。

plan 使用 8 个 NAND CPU（`9-16`）时，会自动取前 4 个（`9-12`）评估 `local4_opt4_n4*` profile，因此一条命令可覆盖 4N 和 8N 矩阵；实际 `load` 仍要求 NAND CPU 数量与 profile 的 `nand_workers` 严格匹配。

默认 plan 只显示 8 个关键 Opt4 对照 profile，每个一行；完整校验仍会跑完全部 profile。需要完整清单加 `--all`，只看某一项加 `--profile local4_opt4_n8_c`（可重复），需要 DSA/WQ 详情加 `--verbose`。

## 3. 加载、回读与绑定

先确认旧实例已经排空并卸载。下面示例使用 8 个独立 NAND owner 和独立协调线程，结果不覆盖测试数据（`preload=existing`，`valid_bytes=268435456`）：

```bash
sudo python3 -B s6-opt4/go.py load local4_opt4_n8_c \
  --num-service-units 4 --workers-per-su 1 \
  --dsa-num-devs 1 --dsa-num-grps-per-dev 4 \
  --dsa-num-wqs-per-grp 2 --dsa-num-engs-per-grp 1 \
  --dsa-wq-sizes 2,30 --dsa-wq-priorities 1,15 \
  --num-dma-descs-per-worker 30 --dma-batch-size 32 \
  --dispatcher-cpus 1-4 --dma-worker-cpus 5-8 \
  --nand-worker-cpus 9-16 --coordinator-cpu 17
```

4D + 4W + 4N + 1C：

```bash
sudo python3 -B s6-opt4/go.py load local4_opt4_n4_c \
  --num-service-units 4 --workers-per-su 1 \
  --dsa-num-devs 1 --dsa-num-grps-per-dev 4 \
  --dsa-num-wqs-per-grp 2 --dsa-num-engs-per-grp 1 \
  --dsa-wq-sizes 2,30 --dsa-wq-priorities 1,15 \
  --num-dma-descs-per-worker 30 --dma-batch-size 32 \
  --dispatcher-cpus 1-4 --dma-worker-cpus 5-8 \
  --nand-worker-cpus 9-12 --coordinator-cpu 13
```

8 核算法对照（A/B/D 均 4D + 4W，无独立 N/C）可直接使用旧 `cpus` 分配，或同时提供 D/W 列表：

```bash
sudo python3 -B s6-opt4/go.py load local4_opt4_direct \
  --dispatcher-cpus 1-4 --dma-worker-cpus 5-8
```

加载后会逐项读取 `/proc/swarmio/read_ftl`，核对：
`event_workers_requested`（请求值）、`event_workers`（生效所有者数）、
`enable_owner_lookup_flush`、`enable_direct_channel_dispatch`、
`enable_dedicated_nand_workers`、`nand_workers`、
`enable_dedicated_coordinator`、`channel_owners`、`role_cpu_map`、
`event_owner_cpus`、`direct_queue_capacity`、`direct_queues`。
还会读取模块参数的 D/W/N/C CPU 列表并核对。任何一项不一致都停止。

普通用户导出结果目录；`sudo` 动作会把文件写回调用者目录，不留下 root 独占结果：

```bash
sudo python3 -B s6-opt4/go.py bind
```

仅在尚未绑定时执行一次。绑定后不要切换到其他 libnvm/BaM 使用者。

## 4. 冒烟、正式测量、诊断与结果

冒烟固定为 512 B、4096 × 16 次主读，保留已有数据区：

```bash
sudo python3 -B s6-opt4/go.py smoke --out ~/swarmio-opt4-results
```

正式测量固定为 512 B 随机读、128 QP、QD 1024，默认 65536 线程 × 256 请求。每组至少预热一轮再跑 3 轮，吞吐轮使用默认 `event_measure_runtime=0`、`event_profile=0`：

```bash
sudo python3 -B s6-opt4/go.py smoke --threads 4096 --reqs 16 --out ~/swarmio-opt4-results
sudo python3 -B s6-opt4/go.py bench --out ~/swarmio-opt4-results
sudo python3 -B s6-opt4/go.py bench --out ~/swarmio-opt4-results
sudo python3 -B s6-opt4/go.py bench --out ~/swarmio-opt4-results
```

每个结果目录包含 `load.conf`、`command.txt`、`before.txt`、`after.txt`、`summary.json`、`bam.log`、`kernel.log`，以及实际 `commit`、模块/BaM SHA256、主读 MIOPS、额外读和事件计数。重新加载不同的 profile 后才能比较其吞吐。结果默认落在 `s6-results/v2-readftl-stage2-opt4/<profile>-512B-时间戳/`。

诊断轮单独加载并显式打开两项计时，不能用吞吐值：

```bash
sudo python3 -B s6-opt4/go.py load local4_opt4_n8_c \
  --measure-runtime --profile-events \
  --num-service-units 4 --workers-per-su 1 \
  --dispatcher-cpus 1-4 --dma-worker-cpus 5-8 \
  --nand-worker-cpus 9-16 --coordinator-cpu 17
```

## 5. 排空和卸载

先停止所有外部 BaM/libnvm 使用者。以下命令由用户显式执行：

```bash
sudo bash scripts/load.sh --prepare-unload
sudo bash scripts/load.sh --unload
```

不要清空计数器冒充排空，也不要在生产者或 DMA/CQ 未停止时复用旧 target。正常卸载允许已提交请求、远期事件、DMA 与 CQ 排空；暂停/复位会阻止新窗口并等待已开窗口确认。

## 6. 拓扑矩阵与限制

- 8 核算法对照：`local4_opt3_all` 是新代码上关闭全部 Opt4 开关的 A；`local4_opt4_owner_flush` 是 B；`local4_opt4_direct` 是 D。A0 的历史基线仍由原 `s6-opt3`/`ad8f5a8` 提供，正式比较以同机新测 A 为准。
- 4D+4W+4N+1C：`local4_opt4_n4_c`，13 核预算（系统/IRQ 另计）。
- 4D+4W+8N+1C：`local4_opt4_n8_c`，17 核预算。
- 8N 归属 8 个 Channel，每个 Channel 一个静态所有者；4N 时每个所有者处理两个 Channel。
- 扩大 W（W12_4/W12_8）、缩小描述符预算（D15）、固定 N 加 W/W21 都由 `--workers-per-su`、`--num-dma-descs-per-worker` 和 profile 组合；X25 需要 `--dsa-num-devs 2 --num-service-units 8 --workers-per-su 1`，若机器没有第二台可用 DSA 则跳过，不要伪造 DSA 数量。
- 直投第一版仍依赖 `owner_lookup_flush` 与 `event_batch`；非法组合由内核和本工具明确拒绝。
- 直投开启 lookup_ordered_append 时会利用已有单调段归并。跨通道完成归并与 PCIe 发布保持原路径。
- 诊断已覆盖直投准备/锁等待/持锁、LOOKUP 三类路径和每窗口 I/O 汇总；逐窗口 D 批长/背压时长、逐代号 N 输入/空窗/偏斜、W 的专用 DMA/target/CQ 重试累计尚未补齐，详见 `docs/read-ftl-stage2-opt4.zh-CN.md`。
