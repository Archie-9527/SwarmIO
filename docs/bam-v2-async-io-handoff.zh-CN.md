# BaM v2-async-io 开发与使用交接

更新于 2026-12-14。本文用于把 SwarmIO 上的 BaM 异步 GPU 读项目交接给新的开发者或 AI 对话。

## 当前状态

- BaM 是 `SwarmIO/bam` 子模块。异步代码在 `v2-async-io`，本次核对的提交为 `a16b6b2`。同步对照在 `v2-baseline`，该分支已核对的插桩修复提交为 `dfbd87b`。SwarmIO 父仓库的整体采集脚本版本为 `a2065f2`。
- 当前交付覆盖单 GPU、单 NVMe 控制器、只读页缓存路径。目标是把 I/O 提交、SQ 发布、CQ 消费和应用取结果拆开，让少量应用线程通过多个在途请求获得高吞吐。块写入、脏页回写和多 GPU 共享控制器尚未接入该接口。
- `a16b6b2` 增加同控制器跨 QP 合并附加 READ。默认仍是逐 QP 合批。512 B 实测已把每轮附加 READ 从约 15.4 万降到 275 条。下一步先量出批次三段等待和 Busy 来源，再决定如何改善批次推进。现有吞吐日志已校验命令数和资源归还，跨 QP 模式的真实 DMA 字节级正确性尚待 `page-verify` 补测。
- 开发修改在本地完成，用户把代码同步到测试服务器 `s6` 并运行。继续使用已有 SwarmIO 实验盘和 libnvm 绑定。用户要求避免为准备参考数据频繁切换或重载驱动，以免影响同机其他真实 SSD 或数据。

| 里程碑 | BaM 提交 |
| --- | --- |
| 队列 microbenchmark、DMA 窗口和控制器页大小修复 | `074b3a4`、`ef47c28`、`2f880db` |
| 完整异步页读取 | `920e600` |
| 单 DSA 吞吐扫描及 512 B / 4 KiB | `c0aa96c`、`4cce8e0` |
| CQ 故障检查间隔 4096 次轮询 | `d9d0486` |
| 同 QP 合并附加 READ | `2fdb06b` |
| SQ 发布分段、阶段采样、SQ/CQ 驻留信息 | `ee30838`、`7c15ad6`、`80f6572` |
| 同控制器跨 QP 合并附加 READ | `a16b6b2` |

## 实现与维护入口

`PageReader` 由 host 创建，独占一个控制器上的新建 QP 和自己管理的 DMA 数据区域，必须比 kernel 和所有句柄活得更久。`device_view()` 得到 `DeviceReader`，可按值传给 cooperative kernel。每个 QP 恰好一个 CQ lane，`dedicated` 另有一个 SQ lane。停止时调用 `stop_accepting()`，继续消费已接收的句柄，等待服务退出和 kernel 同步，再做 `reader.audit()` 并释放资源。

| 阶段 | 行为 | 源码 |
| --- | --- | --- |
| 提交及资源申请 | `async_read_page()` 命中时直接复制。加载中的同页请求共享底层加载，各有自己的句柄和 `dst`。首次缺页为请求、缓存槽和 CID 分配资源，最后申请 SQ ticket。普通请求保留一个附加 READ 可用的 SQ 位置；成功拿到 ticket 后必须填满并发布。 | [`async_io.h`](../bam/include/async_io.h)、[`async_io_device.cuh`](../bam/include/async_io_device.cuh) 的 `submit()`、`reserve_cid()`、`reserve_sq()` |
| 写入 SQE | 从 range 和页号计算 LBA，PRP 通过 DMA 映射指向 GPU 缓存槽。SQ ticket 决定环槽，CID 标识命令。先写命令状态和 SQE，再通过系统级 fence 先于就绪标记发布 SQE 字节。 | `DeviceReader::write_sqe()` |
| SQ doorbell | `dedicated` 中应用完成就绪标记后即可继续，SQ lane 从当前尾部扫描连续就绪项，按 `sq-batch`、`sq-wait-us` 或排空条件发布。`direct` 中应用也会尝试推进相同的连续前缀、写 doorbell，CQ lane 负责补发。`sq-batch` 是触发阈值。 | `DeviceReader::publish()`、`run_sq()`、`run_cq()` |
| CQ 消费 | 单个 lane 按各自 CQ 的逻辑 head 消费。物理槽由 head 对环大小取模得到，每圈期望的 phase 翻转。phase 匹配时核对 SQID、CID、SQHD 和命令状态并推进 head；遇到不匹配的队首就结束本轮。SQHD 回收 SQ 环槽，CQ doorbell 归还已消费的 CQ 槽。 | `DeviceReader::consume_cq()`、[`nvm_cqe.h`](../bam/include/nvm_cqe.h) |
| 软件完成与取结果 | 概念上的 `state[qp][cid]` 对应每个 `detail::Queue` 的 `commands[cid]`。命令记录指向缓存槽；槽位状态在完成路径用 release 发布。`check_and_load_page()` 按 `ReadHandle {request_index, generation}` 查询，acquire 读取终态，成功时复制数据，终态只消费一次。CID 可在应用取走结果前归还，缓存槽仍受句柄引用保护。 | `detail::Queue`、`detail::Command`、`finish()`、`check_and_load_page()` |

`ReadStatus` 有 `Success`、`Pending`、`Busy`、`Failed`、`InvalidHandle`。`Pending` 表示请求已经接收，应用应保留目标缓冲区并继续履行句柄生命周期。`Busy` 表示本次提交未接收，可以重试。故障排空依赖 SwarmIO 的控制器状态约定，确认 `CSTS.RDY=0` 后才强制结束仍在途的加载。当前 CQ 故障探测每 4096 次轮询执行一次。原版对照脚本使用 `BAM_SWARMIO_FAULT_EXIT=1` 和按 4096 次间隔构建的基线程序。

原版 `nvm-block-bench` 在原 BaM 路径中由应用线程写 SQE、争用 SQ tail 锁、推进连续就绪前缀。没拿锁的线程检查自己的标记是否已被别的发布者清除。应用线程随后扫描 CQ 查找自己的 CID，完成本轮后再发下一条。异步 `window=1` 仍由专用 CQ lane 消费硬件 CQ，应用只查软件状态，但每个应用 lane 的在途请求数同样限制为一。`window>1` 才能用少量应用线程保持多条请求在途。

在吞吐模式，256 QP 对应每个服务角色 256 lane、8 warp。`--block-threads 64/128/256` 分别对应每个角色 4/2/1 个服务 block，也会改变应用 block 和 kernel 驻留布局。在 `dedicated` 模式 SQ 和 CQ 各有这套 block。`entry_sms` 记录 block 入口实际落在哪些 SM，GPU 的整 kernel 驻留资源另见 `resources.csv`。

## 附加 READ 与正确性

- 主 CQE 成功后，缓存槽继续保持加载状态。附加 READ 沿用 BaM 用于数据可见性的做法，读同一 namespace 中代表性主读起始位置的 1 个 LBA。软件的 release/acquire 负责线程间完成记录交接。目标平台上的 PCIe DMA 数据可见性需要独立验证。解释机制可从[原始设计的数据可见性说明](bam-async-io-implementation.zh-CN.md#数据可见性和运行进展)继续阅读。
- 原版 `page_cache.h` 的 `read_data()` / `enqueue_second()` 使用共享 `q_tail`、`q_head` 和 `q_lock`。一条附加 READ 可以为同一缓存的多个 QP 推进水位。观测到的约每万条主 READ 发一条附加 READ 是全轮比例。
- 异步逐 QP 模式由每个 CQ lane 独立记下成功主 CQE。达到 `--extra-batch`（最多 64）、`--extra-wait-us` 到期或关闭接收后，尝试提交附加 READ。超时从该 QP 待合批队列首次变为非空开始。批首 CID 作为代表，附加 CQE 到达后发布整批状态，出错时该批返回设备错误。
- `--controller-extra-threshold N` 启用跨 QP 模式。它以每轮 CQ 消费为单位增加全控制器的已观察序号，达到阈值或满足超时、排空条件后，由有待处理请求的 CQ lane 抢占附加 READ 发送机会。提交时冻结序号截止值，全控制器最多一条附加 READ 在途。其 CQE 成功后推进覆盖水位，各 lane 回收自己 QP 上已覆盖的请求。超过截止值的主 CQE 留到下一批。该模式使用 `--extra-wait-us`，逐 QP 的 `--extra-batch` 只影响对照组。
- 跨 QP 阈值只触发尝试，实际批次可以更大。上一条附加 READ 在途时，各 QP 可以继续累积成功主 CQE。发生附加 READ 错误时，reader 关闭接收，保留最后一次成功的水位。尚未覆盖的加载在各自主 READ 收尾后返回失败。继续开发时保护 CID、DMA 槽、截止值和错误状态的所有权，保证每轮覆盖一次、最终无泄漏。

## 编译与环境

沿用 Linux + CUDA GPU + 单 DSA 的 SwarmIO 实例。两种测试使用同样的 512 B namespace LBA。SwarmIO 的时序单元 `io_unit_shift` 分别取 9（512 B）和 12（4 KiB）。限速实验的名义 `target-miops` 分别为 10 和 4。此参数用于计算调度服务间隔，实测物理 IOPS 还受负载和设备路径影响。区分 `$device` 的 libnvm 字符设备与 `$bdf` 的 SwarmIO PCI BDF，切换实例后一起更新。benchmark 会初始化指定的实验控制器，运行前退出占用该实例的其他负载。

在服务器的 `~/SwarmIO/bam` 执行。已有正确配置的 `build-study-async` 时可直接执行构建一行。首次配置前，先确认 CUDA 路径和包含 `cuda/atomic` 的 CCCL 目录；下面以 `s6` 的 CUDA 13.2 为例。FindCUDA 若捡到 `/usr/bin/nvcc`，检查两个编译器参数及 CMake 缓存。

```bash
cd ~/SwarmIO/bam
git switch v2-async-io
git log -1 --oneline

cuda_root=/usr/local/cuda-13.2
cccl=/path/to/verified/cccl/include
test -x "$cuda_root/bin/nvcc" && test -r "$cccl/cuda/atomic" &&
cmake -S . -B build-study-async \
  -DCMAKE_BUILD_TYPE=Release -DBAM_IO_PROFILE=OFF -Dno_module=ON \
  -DCMAKE_CUDA_COMPILER="$cuda_root/bin/nvcc" \
  -DCUDA_NVCC_EXECUTABLE="$cuda_root/bin/nvcc" \
  -DCUDA_TOOLKIT_ROOT_DIR="$cuda_root" -Dcuda_cccl_include="$cccl" &&
cmake --build build-study-async --target async-io-benchmark-module --parallel

bench=build-study-async/bin/nvm-async-io-bench
python3 benchmarks/async-io/run_throughput.py --help | rg controller-extra-threshold
"$bench" --help 2>&1 | rg controller-extra-threshold
```

`--controller-extra-threshold` 同时要求新版 Python wrapper 和新版 CUDA 二进制。Python 报 `unrecognized arguments` 时先核对脚本版本，二进制报 `Unknown argument` 时核对构建产物。吞吐用 `BAM_IO_PROFILE=OFF`。异步 SQ 发布用运行时 `--sq-publish-profile` 或 `--sq-publish-breakdown`，阶段和 SM 位置采样用 `--stage-profile-stride 512`，应单独采样并比较插桩开销。原版需分别构建 `BAM_IO_PROFILE=OFF` 的吞吐版本和 `ON` 的采样版本，构建及采集命令见[整体采集说明](bam-io-collection.zh-CN.md)。

## 复现及输出

### 最新 512 B 附加 READ 策略 A/B

从 `~/SwarmIO/bam` 用 Bash 执行。设好同一个 512 B、`target-miops=10` 实例的 `$device` 和 `$bdf`，保持现有绑定。两组使用相同二进制，跑三次，第二组只增加 `--controller-extra-threshold`。可先在调用行末加 `--dry-run` 检查参数。需要测 4 KiB 时换到 `io_unit_shift=12`、`target-miops=4` 的实例，同时修改设备变量、`--io-bytes 4096`、`--ops 1048576`、`--cache-slots 32768` 和输出路径。

```bash
bench=build-study-async/bin/nvm-async-io-bench
out="results/512b-controller-extra-$(date +%Y%m%d-%H%M%S)"
for scope in qp controller; do
  follow_up_args=()
  if [ "$scope" = controller ]; then
    follow_up_args=(--controller-extra-threshold 1024)
  fi
  sudo python3 benchmarks/async-io/run_throughput.py \
    --binary "$bench" --device "$device" --bdf "$bdf" \
    --io-bytes 512 --qps 256 --queue-depths 512 \
    --threads 32768 --window 8 --block-threads 64 --ops 4194304 \
    --cache-slots 65536 --sq-mode dedicated --sq-batch 1 --sq-wait-us 4 \
    --extra-batch 64 --extra-wait-us 512 --repeats 3 \
    "${follow_up_args[@]}" --out "$out/$scope" || break
done
```

[`run_throughput.py`](../bam/benchmarks/async-io/run_throughput.py) 只检查并使用已绑定的单 DSA 实例。[`main.cu`](../bam/benchmarks/async-io/main.cu) 负责选项、校验和日志，[`page_workload.cuh`](../bam/benchmarks/async-io/page_workload.cuh) 负责角色分配和应用请求窗口。

`config.json` 保存参数、设备配置和二进制哈希，`trials.csv` 保存逐轮值，`summary.csv` 保存三轮中位数，原始 `.log` 保存 `sq_published`、`sq_reclaimed`、CQE 和覆盖计数。两种策略在无缓存命中的吞吐实验中均应满足 `completed == main == extra_covered` 和 `sq_published == sq_reclaimed == main + extra`，并在退出时无未归还 CID、请求记录和缓存引用。

| 指标 | 口径 |
| --- | --- |
| 逻辑 IOPS | 应用已消费的逻辑读数 / kernel 时间 |
| 物理 IOPS | 该轮实际发布并校验收尾的 NVMe READ，总计主 READ 加附加 READ / kernel 时间 |
| 主 READ / 附加 READ | `main / extra` |
| SQE / SQ doorbell | `sq_published / sq_doorbells`，在无命中吞吐模式可从 `(logical_ops + extra_reads) / sq_doorbells` 得到 |
| Busy / 逻辑读 | `busy / logical_ops`，表示重试频度。它混合了多类资源忙和重试行为，不能直接换算成等待时间。 |

### 功能冒烟与数据校验

`queue` 检查 phase 回绕、SQHD、CID 复用和软件错误交付；`saturation` 检查队列满时附加 READ 能否推进。队列原型的 `--window` 表示每 QP 的在途额度，`page` / `page-verify` / `throughput` 表示每应用 lane 的在途句柄数。大规模队列原型可以先限制 `--window 32`，缩小 DMA 数据映射。归档里部分早期 256 QP 测试曾因默认窗口的映射规模触发 `Failed to map device memory`。

`page` 在空的实验盘上可以冒烟，不需要参考文件。`page-verify` 使用已独立确认的同一实例、同一 LBA 区域的原始字节。目前该模式按 4 KiB 页验证，参考文件必须恰好 `--pages * 4096` 字节，宜让相邻页内容可区分。只有在参考数据已就绪时运行下面的命令。没有已知内容时，将数据验证记为待测。

```bash
sudo "$bench" --device "$device" --mode page-verify \
  --reference "$reference" --lba "$lba" --pages 16 \
  --qps 32 --queue-depth 512 --window 4 --requests 2048 \
  --cache-slots 8 --cache-ways 4 --request-slots 64 \
  --sq-mode dedicated --sq-batch 1 --sq-wait-us 4 \
  --controller-extra-threshold 8 --extra-wait-us 64
```

更完整的队列、错误注入和页接口命令见 [microbenchmark 说明](../bam/benchmarks/async-io/README.zh-CN.md)。原版对照、分阶段插桩和 SQ/CQ 资源采集使用父仓库 `script/collect_bam_io.py`。它每次只接受一个 `--io-bytes 512` 或 `--io-bytes 4096`，并核对生效的 `io_unit_shift`。当前跨 QP A/B 由 BaM 子模块的 `run_throughput.py` 执行。

## 已取得的表现

### 应用线程和 SQ 发布

- 早期 512 B `window` 实验固定名义在途额度 `threads × window = 24,576`，256 QP／QD 512。`24576×1`、`8192×3`、`4096×6`、`3072×8` 分别达到 **11.076、11.093、11.072、11.003 M** 逻辑 IOPS。同一轮显示，多在途使应用线程从 24,576 降到 3,072，逻辑吞吐约保留 99.3%。这组历史结果与后来的 10 MIOPS 限速结果分开使用。
- 历史同形状 512 B `direct` vs `dedicated` 实验中，专用 SQ lane 的收益不能只从 doorbell 次数解释。例如应用侧 CAS 采样中，`direct` 有约 413 万次尝试、341 万次失败，专用模式的应用提交路径无这项 CAS。带采样的 `direct` 不是原版 `nvm-block-bench`。对比原版时用原版程序的 SQ 发布和锁路径采样，区分“队首到目标 SQE 连续就绪 → 门铃”与“拿到锁 → 扫描结束 → 写门铃”。
- 最新限速下，固定 `extra-batch=64`、`extra-wait-us=512` 时，`sq-batch=1/8/32` 的物理 IOPS 中位数为 **9.445/9.365/9.364 M**。固定 `sq-batch=8` 后，`sq-wait-us` 从 4 到 64 µs 使 SQE/doorbell 从 **1.44→3.89**，门铃次数减少 **63%**，物理与逻辑 IOPS 各档相对 4 µs 变化均不到 0.2%。在这一负载下，进一步减少 SQ 门铃次数没缩小吞吐差距。SQ 发布等待的延迟代价这轮未测。

### 分粒度限速下的原版对照

两种粒度分别运行，以下取对应归档 32,768 应用线程处三轮中位数。异步版使用逐 QP `extra-batch=32`、`extra-wait-us=4`。原版和异步的 LBA 分布和数据消费路径有差异。原版使用 128 MiB 范围内每个线程选定的 LBA，异步吞吐模式在更大的区域按确定性伪随机排列读不同页，应用取结果时复制到 `dst`。

| I/O 粒度 | `target-miops` | 原版逻辑 MIOPS | 异步逻辑 MIOPS | 异步物理 MIOPS | 异步每条附加 READ 覆盖 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 512 B | 10 | 9.630 | 7.957 | 9.250 | 6.15 |
| 4 KiB | 4 | 3.442 | 2.412 | 3.657 | 1.96 |

原版在这两组里约每万条主 READ 发一条附加 READ，逻辑和物理 IOPS 很接近。异步版的 4 KiB 附加 READ 虽然只读 512 B，仍占一个 SwarmIO 时序单元。固定 `extra-batch=32`，在之后的 512 B 短试验里把 `extra-wait-us` 从 4 调到 128 µs，逻辑吞吐从 7.760M 升到 8.424M。该短试只有 1,048,576 条读及 32,768 个 cache slots，应与上表和最新 A/B 分开。

### `a16b6b2` 的 512 B 跨 QP A/B

同一个二进制、同一实例、256 QP／QD 512、32,768 个应用线程、`window=8`、每轮 4,194,304 次读。6 轮均完成计数和资源回收校验。表中为三轮中位数。

| 指标 | 逐 QP | 跨 QP，阈值 1024 |
| --- | ---: | ---: |
| 逻辑 MIOPS | 9.168 | 9.250 |
| 物理 MIOPS | 9.504 | 9.251 |
| 每轮附加 READ | 153,570 | 275 |
| 主 READ / 附加 READ | 27.3 | 15,252 |
| Busy / 逻辑读 | 118.4 | 149.7 |

附加 READ 减少 99.82%，逻辑 IOPS 中位数增加 0.9%，两组逻辑吞吐的三轮范围重叠。物理 IOPS 含附加命令，策略消除附加命令后该指标自然改变。单批最大实际覆盖达 **55,662**，远大于触发阈值 1,024，待对批次推进做分段测量。归档没有按阶段记录等待，也没有用参考文件比对数据。

原始归档保存在用户本机桌面，需要移交原始数据时，可随本文一同附上 `512b-controller-extra.tar.gz`、`512b-sq-wait-tar.gz`、`512b-sq-batch.tar.gz`、`bam-io-study-512b.tar.gz` 和 `bam-io-study-4096b.tar.gz`。4 KiB 归档的内部目录带旧的 `512b` 前缀，以 CSV 的 `io_bytes` 为准。最初混用 512 B 时序单元测试 4 KiB 的结果已经弃用。

## 下一步的开发顺序

1. 为跨 QP 策略加低开销、可关闭的采样。测量从主 CQE 被观察到其所属附加 READ 冻结截止值并提交、从附加 READ 提交到附加 CQE、从附加 CQE 到 `finish()` 发布页可读这三段时间。第二段如占比高，再用 SQ doorbell 时间拆出 SQ 等待与设备完成时间。记录样本数、均值、P50/P99、批次大小分布和轮次间隔，并用无插桩结果衡量采样扰动。
2. 将 Busy 按成因计数，至少区分页缓存集合锁或槽位不足、请求槽不足、CID 不足、SQ ticket 不足。现有 Busy 总数上升 **26.4%**，无法凭总数断定是哪种资源。应用请求从最终可读到实际消费的时间也会影响槽引用持有，因此可以和回收采样一起记录。
3. 先依据采样决定要优化的环节，再比较同一二进制下的阈值或等待时间。若证实单条附加 READ 在途是主要阻塞，再设计有限多批在途，保留每批截止值和完成状态，处理乱序完成、错误、CID 复用及停止排空。用逐 QP 模式作为 A/B 对照。性能通过条件同时看逻辑 IOPS 和延迟，正确性用 `page-verify` 验证后再扩大使用范围。
