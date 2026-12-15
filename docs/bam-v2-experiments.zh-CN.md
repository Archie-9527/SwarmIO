# BaM 512 B 异步读实验方案

2026-12-15 整理。先用现有 benchmark 确认性能边界，再用少量配置定位等待。计算与 I/O 重叠留到下一个 benchmark。这里列的是实验计划，没有把未完成的 coarse 当作测量结果。

## 执行顺序与交付物

| 次序 | 问题 | 现有支持 | 输出与去向 |
| --- | --- | --- | --- |
| 第一轮 A | 同吞吐下能少用多少线程 | coarse + fine | 原版和异步的稳定达标点、各自峰值、共同目标差距 |
| 第一轮 B | 什么因素会改变 Busy | busy | 18 组对照，筛出最敏感因素。先尝试调配置 |
| 第二轮 | 哪段时间占用槽位，是否被 FIFO 拖住 | 待加可关闭的插桩 | 同时测 Busy 原因、附加读三段、就绪后等待。按实际损失选择下一项 |
| 专项验证 | 能否安全替代附加 READ | 有 4 KiB 参考验证，需补 512 B 和替代路径 | 可并行准备参考数据。正确性通过后才比较成本 |
| 专项验证 | 提前还槽值不值得复制 | 待加三组对照 | 保留默认复制，决定是否另加借用接口 |

### s6 第一轮操作

当前本地 BaM 分支头为 v2-baseline 83fd1f7 和 v2-async-io 59d370c。上轮使用的 dfbd87b / a16b6b2 也要按真实构建记录单独标记。父仓库固定的子模块可能是基线，采集时需要异步工作树中的 run_throughput.py。不要把 checkout 的 HEAD 直接当作已构建二进制版本。保留两个二进制的哈希、baseline 的 benchmark.json 和实际加载模块的构建记录，同一批内保持不变。

上次 coarse 只完成 1024 线程三轮。2048 初始化失败后单点连续 20 轮通过，不能确定故障已消失。父仓库 0acc036 修正了管理门铃复位，拉取代码不会改变已加载的模块。无需为本轮主动切换驱动。若同一错误再次出现，保存失败目录、完整 benchmark.log、command.json 和当时的 SwarmIO 内核日志，暂停长扫，先验证复位修复。当前脚本无断点续测，不能从残缺的 coarse 生成 fine。新尝试使用新目录。

使用 Bash，保持已有单 DSA 实验设备独占。以下设备名仅沿用上次的 s6 绑定，先核对 BDF。脚本会初始化控制器。若无法在 results 下创建目录，改用自己可写的新路径。

```bash
cd ~/SwarmIO
device=/dev/libnvm0
bdf=$(basename "$(readlink -f "/sys/class/misc/$(basename "$device")/device")")
out="results/bam-512b-study-$(date +%Y%m%d-%H%M%S)"
printf '%s\n' "$device" "$bdf" "$out"
git -C bam branch --show-current
scan() { bash script/bam_s6_scan.sh "$1" "$out" "$device" "$bdf"; }
scan verify && scan check > /tmp/bam-s6-plan.txt && scan coarse
```

核对 coarse/peak.csv 与 coarse/runs.csv。无容量限制时应有 393 个 ok，不包括两次预热。capacity 记录为不可测，不能填成 0 IOPS。出现 failed、曲线缺失、配置变动时停止。确认 coarse 完整后在同一 shell 运行：

```bash
scan fine && scan busy && scan pack
```

交付整个 $out.tar.gz。脚本按粗扫的共同目标挑选两个 window，若未达标按峰值补选。第一个 fine 目录包含原版细扫，第二个目录的原版只有 32768 锚点。合并时按实际点和配置去重，不能把第二个目录的 baseline peak.csv 当作全局峰值。Busy 应有 18 个目录、每个 5 个成功样本。保留 .log 中的 app_queries。

### 如何根据结果选下一步

用三个代表配置做第二轮。选择共同目标下线程最少的稳定点、同一线程数较小的 window，以及 32768×8 压力点。若未达到共同目标，使用异步自身 T99 并报告差距。先测无插桩，随后穿插开关插桩，每种至少五轮。统一用每轮逻辑 IOPS 的中位数、范围及端到端 P99。现有 throughput 没有端到端 P99，待插桩后再报告。若收益小于重复间波动，先加样本。

| 第一轮信号 | 验证动作 |
| --- | --- |
| 同吞吐下小 window 已大幅降低 Busy | 优先选小窗口，核查 Pending 和端到端延迟是否反向增加 |
| 增加 Request 有效，增加缓存无效 | 核查 request_probe 的频率、耗时和实际池占用，再考虑分配器 |
| 无 victim 主因是 loading | 分离主读服务和附加读三段。对照逐 QP 和跨 QP，判断是否要改批次推进 |
| 无 victim 主因是 readable 且有引用 | 测第 4 节 FIFO 阻塞及第 5 节提前还槽收益 |
| 附加命令已很少且等待也短 | 保留当前机制，继续完成字节校验，降低替代机制的性能优化优先级 |

## 1　多少线程能持续达到峰值附近

沿用 [构建与设备检查](bam-io-collection.zh-CN.md) 和现有单 DSA 绑定。确认 512 B LBA、io_unit_shift=9、target-miops=10，无其他负载，两个程序均为 BAM_IO_PROFILE=OFF。只用指定实验实例，程序会初始化控制器。256 QP、QD 512、64 threads/block。异步用 dedicated，先测跨 QP，另跑逐 QP 对照。首次先 dry-run。

粗扫原版 1024～32768 步长 1024，补 40960、49152、65536。异步 512～8192 步长 512，补 10240、12288、14336、16384、20480、24576、28672、32768。window 为 1、4、8、16。每点 3 轮。fine 在达标区间及峰值附近按 64 步长各测 7 轮。默认跨 QP 阈值 1024。逐 QP 仅在 busy 中做两处配对，完整逐 QP 曲线需额外测量。

- 每线程请求数取 floor(4194304/T)，实际总数写入 runs.csv。异步页域固定为 4194304。取整少于 T 次读，T≤65536 时偏差小于 1.563%。边界复核时可延长轮次，注意页域和实验盘容量随 ops 改变。保留设备参数、二进制哈希、原始日志。先预热一轮单独输出，重复扫描前后复测锚点。若锚点漂移超过 1%，交替复测两版候选点。
- peak.csv 是各扫描内部的最高中位数及首次达到 95% 和 99% 的点。最终合并同配置多轮原始记录，按线程数重算中位数。报告峰值点、各自 T95/T99、共同目标 0.95 × 原版峰值的最小线程数。异步达不到就标未达到。另列应用线程加 512 服务 lane，及 active_qps。不要按各自 95% 直接计算等吞吐节省率。
- 建议将稳定达标定义为候选点和后两个连续 64 步长点的中位数都达标，候选自身至少 5/7 轮过线。前一个点也达标就继续向下扫。噪声跨线则补到 15 轮并报区间。最大点落在边界时扩扫到驻留或容量限制。非单调时补扫早期局部高点。若需严格确认网格最小值，覆盖所有更低的 64 对齐点，异步再补 32 对齐点。局部扫描只声明已测范围内的结果。
- 两版差异包括原版每线程固定 LBA、128 MiB 区域及按 warp 分配 QP，异步按页散列、无命中且复制到 dst。当前结果回答各自现有 benchmark 的饱和成本。归因到调度机制前，增加相同地址序列、每次消费同样字节数、同一 QP 映射的配对工作负载。单独报告不能共同控制的差异。

## 2　Busy 来源和成本

第一轮用 runs.csv 的 busy_per_read、pending_per_read、active_qps、max_cids_per_qp 和物理命令数。无命中且成功时，每个请求有一次终态查询，因此 Pending 次数为 app_queries − completed。两者均为次数，不代表时间。已有 run_throughput.py 可做只测异步的逐点对照。选 32768×8、共同目标最小线程点以及 4096×8 作锚点。

| 一次只改变一个因素 | 档位 | 观察与判别 |
| --- | --- | --- |
| 固定线程 32768 | window 1/2/4/8 | 找出吞吐不再增长而重试增加的档位 |
| 固定窗口总量 32768 | 32768×1、16384×2、8192×4、4096×8、2048×16 | 分离生产线程数与名义并发量 |
| 缓存容量 | 16384/32768/65536，Request 固定 131072 | 区分缓存压力与 Request 分配 |
| Request 容量 | 16384/32768/65536/131072，缓存固定 65536 | 区分池容量和有限探测失败 |
| 关联度 | ways 2/4/8/16，总槽数固定 | 同看组锁冲突、无 victim 与扫描成本 |
| 完成回收 | 逐 QP 64 与跨 QP 1024，等待均为 512 µs | 观察持槽时间与重试是否同步变化 |

单点模板沿用上面的变量，修改 threads、window、cache-slots、cache-ways、request-slots 和输出目录。每个线程数应整除 ops，此脚本没有逐点取整。非整除时传入 T×floor(4194304/T)，确认页域不变。

```bash
sudo python3 bam/benchmarks/async-io/run_throughput.py \
  --binary bam/build-study-async/bin/nvm-async-io-bench --device "$device" --bdf "$bdf" \
  --io-bytes 512 --qps 256 --queue-depths 512 --threads 32768 --window 8 --ops 4194304 \
  --cache-slots 65536 --cache-ways 4 --request-slots 131072 --block-threads 64 \
  --sq-mode dedicated --sq-batch 1 --sq-wait-us 4 --extra-batch 64 --extra-wait-us 512 \
  --controller-extra-threshold 1024 --repeats 5 --out results/busy-r131072
```

第二轮增加可关闭的诊断。submit 每次只记最先失败的原因，按 lane 累计后汇总，避免每次失败做全局原子加。分组为 set_lock、no_victim、request_probe、cid_probe、sq_full、sq_cas。后两项在 reserve_sq 内分流，只计应用主读。Request/CID 最多探测 8 次，不能称全池耗尽。no_victim 采样记录 loading 和已读仍有引用的槽数。校验六项之和等于 busy。

按 worker 错相抽样 1/512，记录首次尝试→接受、接受→主 CQE、主 CQE→冻结 cutoff、冻结→附加 CQE、附加 CQE→finish、finish→消费、首次尝试→消费。跨时钟只用同一 GPU 全局时间，按请求代次关联。另取每个请求重试次数 P50/P99，含零重试。现有 worker 在重试时会重置计时，不能直接作端到端延迟。比较诊断开关的吞吐及驻留差异。以改变单一资源后对应失败率、等待和吞吐一起改善作为因果证据。验证退避时只推迟下一次提交，持续查询已接收句柄，避免拖延释放。

## 3　附加 READ 能否替代

SwarmIO 的 [worker](../src/worker.c) 在 DSA 完成后标记 copied，worker 或 [committer](../src/committer.c) 由 CPU 写 CQE。需区分 DSA 完成、GPU 观察到 CPU 写入的 CQE 和运行中 kernel 能读到完整数据。CUDA 的 [GPUDirect RDMA 顺序说明](https://docs.nvidia.com/cuda/gpudirect-rdma/#synchronization-and-memory-ordering) 和 [Driver API](https://docs.nvidia.com/cuda/cuda-driver-api/group__CUDA__DEVICE.html) 是判据。单靠软件 release/acquire、GPU threadfence_system、固定等待或 NVMe FLUSH 不能据此建立入站 DMA 可见性保证。

| 组 | 实验实现 | 用途 |
| --- | --- | --- |
| A/B | 逐 QP 与跨 QP 附加 READ | 两个现有对照都先过字节校验 |
| C | 仅在隔离验证程序中，主 CQE 后立即取样，后续保留保护直至确认排空 | 检测旧值或撕裂。并发访问可能有数据竞争，不用于实际读路径 |
| D | 主 CQE 后冻结批次，经系统范围同步的主机通知交给 CPU，CPU 确认写入方已完成并调用 cuFlushGPUDirectRDMAWrites，成功后按批号回执，GPU 才发布对应槽 | 评估用主机往返替代附加命令，统计 CPU 占用、批次延迟和 IOPS |
| E | 主机确认 DMA 完成后，另一次 CPU 发起的 CUDA 工作提交读取数据 | 独立正确性对照，改变常驻 kernel 模型 |

D 先查 GPU/驱动、PCIe 路径、内存映射、CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_SUPPORTED、GPU_DIRECT_RDMA_WRITES_ORDERING 和 FLUSH_GPU_DIRECT_RDMA_WRITES_OPTIONS 对应属性。须确认 HOST 支持、目标上下文、owner 作用域、DSA 完成语义和当前映射确实受保证。若 flush 为 no-op，核对内建顺序是否覆盖实际路径。多个写入路径、API 不支持或顺序无法论证时标为未验证。独立主机线程设置超时，防止与常驻 kernel 相互等待。先验证前进性再计时。GPU 自主提交是约束时，D/E 只作为对照。

验证步骤：

1. 沿用[交接文档](bam-v2-async-io-handoff.zh-CN.md)的 page-verify 和已知参考数据先做 4 KiB 冒烟。当前 page-verify 固定 4 KiB，扩展 512 B 时同步修改参考文件长度、步长、LBA 映射与比较范围。无独立已知数据则暂停正确性结论，不改绑、不写实验盘。
2. 压测使用可按 LBA 和字偏移区分的已知内容，每槽交替不同页，避开缓存命中。先在 DMA 前预填不同哨兵，留一组不预填的自然复用对照。对首次读取的完整快照逐字节比对，不能靠重读通过。加入故意错位参考数据的负对照，确认能报错。C 组在独立确认 DMA 可见前不得复用槽或释放映射。
3. 分别测 1/32/256 QP、低并发与饱和、小槽高复用与正常容量、512 B 和 4 KiB 匹配时序，覆盖多次环绕。记录实际主读数、首次错误的 QP/CID/槽代次/LBA/偏移、旧页或局部错、延迟分布和排空审计。任一错字节即淘汰。零错误仅报告平台和覆盖量。协议保证与压力测试均通过后再测无校验性能。
4. 低改动备选是在下一批自然主 READ 中选择代表。只有证明它在冻结后才提交、满足原附加读所需顺序且能跨目标 QP 覆盖时才试。低流量或排空仍需兜底，避免等待尚未发出的命令。现阶段不据此删除附加 READ。

## 4　先测队头阻塞，再决定是否实现乱序

现有 run_worker 只检查 completed % window。先保持 FIFO，按请求代次把 finish 的可读时间戳记在受引用保护的槽中，应用消费时保存时间戳。抽样连续完整 worker 序列，按发起顺序离线计算。只看无命中成功路径，window=1 作零阻塞校验。

- 对请求 i，记可读时间 rᵢ、消费时间 cᵢ。若前序最大可读时间 Mᵢ 大于 rᵢ，则它曾被未就绪的前序请求阻塞。计算 max(0, Mᵢ−rᵢ) 的均值、P99、非零比例及总和占 Σ(cᵢ−rᵢ) 的比例。首项记零。剩余时间还含轮询调度和复制。
- 同时统计窗口满且队首未就绪但后项已就绪的时间占比、额外占槽时间及 no_victim。只需对少量 worker 记录提交、就绪和消费事件后离线还原，避免主动查询改变顺序。check_and_load_page 会消费，不能用于旁路探测。
- 用第 2 节固定总窗口组及 32768×8。若阻塞占就绪后持槽时间超过 20% 或 P99 明显受影响，试做每轮最多多探测 2/4 项的轮转版本。按 request ID 绑定 dst，空位独立回收，保持提交页序列一致。比较端到端 P99、查询次数、逻辑吞吐和结果一致性。业务要求顺序交付时另测提前复制、按序交付。20% 是筛选建议。

## 5　复制是否值得

小缓存下保留立即复制作为默认。当前复制发生在应用首次成功消费时，尚未消费的已读槽仍被引用。复制让 dst 的使用时间与缓存槽寿命解耦。32768×8×512 B 对应 128 MiB 目标区，65536 槽只有 32 MiB。9.25 MIOPS 对应约 4.74 GB/s 有效复制量，一读一写约 9.47 GB/s，实际显存流量另测。

采用两因素实验。固定请求序列，槽数 8192/32768/65536，消费后模拟持有时间 0/5/20/100 µs。A 复制后立即还槽，保留 dst 到期。B 保留只读引用到期再归还。两组都保持相同的应用缓冲额度，定时到期释放，期间继续服务其他请求，禁止整线程 sleep。两组读取同样字节并校验摘要。增加 C 复制后仍持槽到期，用 A/C 隔离提前还槽收益，用 B/C 隔离复制开销。记录槽引用寿命、no_victim、显存占用、P99 与吞吐。若短持有时 B 获益而长持有时 A 获益，可考虑可选借用接口。此处只模拟生命周期，不加入计算 benchmark。
