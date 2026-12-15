# s6 上的 BaM 512 B 随机读汇报实验

在已有 SwarmIO v2-baseline 仓库根目录运行。使用现有 script/collect_bam_io.py 和 script/baseline 下的解析器、控制器校验及主机端输出。只操作已绑定的空闲 SwarmIO 实验控制器。脚本不切换分支，不加载、卸载或改绑模块，不写实验盘。每次 benchmark 会初始化实验控制器，请勿与其他负载共用。

## 准备

从压缩包解到 ~/SwarmIO 下，确认 script/report10/build.py 在该目录树中。安装同原实验的 CUDA 13.2、CMake、gcc-12/g++-12、git、tar、psmisc、procps。可用 ipmitool 时会定期检查 BMC 当前 CPU 降频状态；无此工具或查询失败时 health.txt 记 unavailable。先确认已恢复正常供电、频率及无活动保护告警。

```bash
cd ~/SwarmIO
git -C bam fetch origin
export CUDA_ROOT=/usr/local/cuda-13.2 CUDA_ARCH=120 CC=gcc-12 CXX=g++-12 JOBS=4
export PATH="$CUDA_ROOT/bin:$PATH"
python3 script/report10/build.py
python3 script/report10/test_study.py
```

脚本从本地 Git 对象导出 83fd1f7 和 59d370c。浅克隆缺提交时先获取两个分支的历史。默认使用 CUDA_ROOT/include/cccl，必要时设置 CCCL 指向含 cuda/atomic 的目录。独立产物在 bam/build-report10。仅 profile 源码副本增加 GPU 时间戳。两份原版都使用相同的历史 host 校验与 4096 次故障检查。已有 build-study-* 不变。采集中途不要重新编译。

## 采集

单 DSA 对照历史结果用 --dsa 1，双 DSA 用 --dsa 2，分开目录。请事先加载并绑定好 /dev/libnvm0，BDF 0001:10:00.0，GPU 0，512 B LBA，模型 512 B，8 个调度实例，50 µs。默认 --target-miops 10 要求 read_times 为 800 49200。--target-miops 20 要求 read_times 为 400 49600。每 DSA 4 SU，1 worker/SU，DMA batch 32，WQ 2,30，每 worker 30 descriptors。检查 /proc/swarmio/{read_times,num_sched_insts,io_unit_shift}。不要将 20 MIOPS 的结果合入 10 MIOPS。

```bash
cd ~/SwarmIO
dsa=1
target=10 # 双 DSA 20 MIOPS 实验改为 dsa=2 和 target=20
out=results/report-dsa${dsa}-${target}miops
python3 script/report10/study.py --dsa "$dsa" --target-miops "$target" --out "$out"
sudo python3 script/report10/study.py --dsa "$dsa" --target-miops "$target" --smoke --out "$out-smoke" --run
sudo python3 script/report10/study.py --dsa "$dsa" --target-miops "$target" --out "$out" --run
```

首行 study 命令只展示计划。小试仅验证执行与解析，不能用于汇报。正式采集务必等小试成功后再开始。建议在 tmux 内运行，默认约 1500 次进程启动加加密扫描，耗时随机器而变。中断时用一次 Ctrl-C 等待 GPU 排空，不要 kill -9。出现设备错误时先检查 dmesg 和实例健康。相同启动周期、相同二进制和参数下，原命令重跑自动跳过有 result.json 的轮次，未完成目录保留。新实验换输出目录。

## 吞吐与最小线程数

- 每点 256 QP、QD 512、64 threads/block，独立冷读。原版每线程串行，异步固定 window 8、dedicated、SQ 1/4 µs、逐 QP 附加读 64/512 µs，未启用跨 QP。每线程 floor(4194304/T) 条读，实际条数写入 ops；异步页域固定 4194304。吞吐使用实际操作数和 GPU kernel 时间。
- 默认从 64 开始，基础步长 256，原版上限 65536、异步 32768。异步前 8192 每 64 一点。首轮网格每点 3 轮，按固定种子混排。实测峰值、首次越过 95%、99% 和共同目标附近再按 64 补测。--step 64 做全区间穷举，--base-max 131072 或 --async-max 65536 可扩边界，修改选项需另建目录。超出 cooperative 驻留限制返回 77 且有 CAPACITY 标记时记 capacity，不当零吞吐。若峰值在边界，不宣称已饱和。
- curve.csv 每点中位数、范围、CV 和物理 IOPS。peaks.csv 的 peak_threads 为最高中位数点，同值取小者。t95/t99 为首次达到各自峰值 95%/99% 的已测应用线程数，_stable 为从该点开始连续三个已测点均达标。加密一次后重新选峰，所有最小值只对已测点成立。common_threads 共同门槛为原版峰值 × 95%，空白表示未达到，不能用各自 T95 直接算等吞吐节省。另列异步 256 SQ + 256 CQ 服务 lane。原版应用 warp 数小于 256 时不能使用全部 QP，配置队列数不等同活跃数。
- controls.csv 的 confirm-* 分别独立复测 5 次，核对候选中位数是否仍过线。正式表格同时报告扫描和复测结果，若不稳定不要称最小饱和线程数。检查 warmup 与 end-anchor 的 32768 线程漂移及 health.txt。正式性能只用无插桩结果。runs.csv 逐轮记录，按目录内 command.json、log.txt 和 result.json 可追溯。manifest.json 保存源码、哈希和设备参数。

## 阶段与 CQ 扫描

原版在自身峰值、T95、32768 线程去重后各 3 轮，每轮前跑相同线程数的无插桩对照。controls.csv 内 profile 的 median_overhead_pct 为 100×(1−插桩/对照)。原有插桩记录全窗口 ready 前缀、doorbell 和锁统计，额外计时会扰动性能。默认每 QP 每组 512 张 ticket 错开取一个样本，最多覆盖每 QP 前 131072 张，极小线程点可能只覆盖前段。--stride 256 可提高采样密度。原始 profile-requests.csv 保留主读和附加读，分析只取 main 成功样本。

- stages.csv 选 trial=pooled 汇总同线程数各轮样本。单位 ns。share_pct 为该阶段总时长除以同一 scope 的总时长，share_of_io_pct 统一以主读时长为分母。不要将父阶段 submission 和子阶段重复相加。每请求用 GPU globaltimer，跨线程发布按 QP、ticket 关联实际批次。
- scope=io 从 get_cid 入口到主 READ 检索命中自身 CQE。submission 截止写 SQ doorbell 指令后，db_to_poll_gap 为发门铃后到本线程开始轮询的非负间隔，poll_after_db 为剩余 CQ 轮询。若本线程在同伴写门铃前已经轮询，重叠时间计入 submission。主读终点不含 cq_dequeue、附加读和归还 CID。各阶段是等待路径耗时，多个 GPU 线程可重叠。
- cq_and_sq.csv 中 scan_rounds 为每条主读从 head 开始搜索的轮数，含命中轮，restarts 为重扫次数。cqe_checks 为检查的 CQE 槽数，等于 cqe_phase_misses + cqe_other_cids + 1，重复检查也计数。cq_poll_ns 为原始完整轮询时间，overlap_ns 为与 SQ 的重叠。io_ns 和 sq_ns 为两个分母。报告 mean、p50、p95、p99 和样本数。CQ 时间含设备等待、退避与检查，不能全归为可消除的 GPU 开销。
- scope=sq 的顺序为 get_cid、construct_sqe、before_ticket（含探针准备）、get_ticket、wait_slot（含采样判定）、copy_sqe、setup_and_ready（复制外的准备及就绪时间戳开销）、wait_predecessors（前序 SQE 补齐）、wait_publisher（连续前缀就绪到发门铃）、db_issue（MMIO 指令区间）。ready 时间戳在 release 标记之前，wait_publisher 含标记、等同伴、争锁、扫描等，不能当成纯锁等待。db_issue 不是设备接收延迟。批次内多请求共享一次 doorbell，不能将每请求时间相加解释为硬件总开销。
- lock_paths.csv 提供抢锁成功、同伴立即推进、轮询后推进的线程及采样 SQE 统计，含附加 READ。cq_and_sq.csv 的 peer_no_lock 均值表示采样主读中未获得锁的比例，sq_tail_lock_attempts/failures/waits 分别是尝试、失败和等待轮数。controls.csv 的 sq-control 在异步 T95、峰值和 32768 上交替测 direct 与 async（dedicated），两者固定 window=8。direct 路径仍有 CQ 补发，服务线程与驻留开销也有差别。对照支持评估独立 SQ warp 的收益，不能预设其必然获益。
- 原版每线程读固定随机 LBA、128 MiB 范围，异步使用不重复页并复制到 dst。两者体现当前程序的线程需求；不要将差值全部归因于 CQ 或 SQ。该轮校验计数和资源回收，未做逐字节数据验证。

## 20 MIOPS 双 DSA 汇报精简版

选点来自双 DSA 首轮扫描。原版测 1024、4096、8192、18432、32768，异步测 1024、2048、4096、6144、27136。两条曲线共 10 个吞吐配置。默认每点三轮，在原版 32768 线程另跑三组无插桩与插桩对照，共启动 36 次 benchmark。保留主读全过程和 SQ 发布阶段的耗时占比及 CQ 扫描次数。插桩结果按 `trial=pooled` 取数。

```bash
sudo python3 script/report10/study.py --dsa 2 --target-miops 20 \
  --compact --out results/report-dual-20-compact --run
```

用 `curve.csv` 画吞吐曲线，`stages.csv` 画阶段占比，`cq_and_sq.csv` 查扫 CQ 次数，`controls.csv` 查插桩扰动。十个点支持展示已测曲线和最高点，最小饱和线程数需要更细的边界采样。

## 八个相同线程点的吞吐对照

```bash
sudo python3 script/report10/study.py --dsa 2 --target-miops 20 \
  --paired --out results/report-dual-20-paired --run
```

在 1024、2048、4096、6144、8192、18432、27136、32768 线程下，原版 BaM 和异步 window=8 各跑三次，共 48 次。每对相邻执行，交替安排先后顺序。comparison.csv 给出两个实现各自的逻辑 MIOPS 中位数与实测范围，以及异步相对原版的变化百分比。
