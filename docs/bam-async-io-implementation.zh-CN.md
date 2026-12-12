# BaM 异步 GPU I/O 开发交接

## 目标与开发起点

在 SwarmIO 的 BaM 子模块上实现面向 GPU 应用的异步页读取。应用提交缺页读取后可以继续执行计算。专用 CQ warp 消费 NVMe 完成项，应用在需要数据时查询自己的请求，再把 GPU 页缓存中的数据复制到指定缓冲区。后续增加专用 SQ 服务，单独评估合批发布的收益和等待代价。

首个可交付版本面向**单 GPU、单 NVMe 控制器、同一 CUDA 应用内的只读路径**。工作环境沿用现有 SwarmIO 服务器和实验 namespace。应用在初始化阶段已经准备好 range 对应的后备区域，沿用 BaM 的 range 到 LBA 映射方式。脏页写回、多 GPU 共享控制器和跨进程调用放在后续阶段。

- 从 `SwarmIO/bam` 的 `v2-baseline` 开始。交接时 BaM HEAD 为 `4123fc4`，工作区已有未提交的 SQ/CQ doorbell 写入计时改动。接手时先核对父仓库和子模块的 `git status`、HEAD 以及差异。若使用新 checkout，确认子模块是否已包含这些本地改动。
- 现有同步 `nvm-block-bench` 是性能对照。异步路径使用独立的 benchmark 入口或显式切换项，沿用 `BAM_IO_PROFILE=OFF` 编译移除插桩的约定。
- 服务器的 CUDA 路径、架构和设备绑定见[现有构建说明](build-bam-swarmio.zh-CN.md)。对照实验从已绑定至实验设备的 `/dev/libnvm0` 读取。

## 复用点与修改入口

| 文件和入口 | 当前能力 | 实现任务 |
| --- | --- | --- |
| [`bam/include/ctrl.h`](../bam/include/ctrl.h) 的 `Controller`、[`bam/include/queue.h`](../bam/include/queue.h) 的 `QueuePair` | 建立 admin queue 和 GPU SQ/CQ，按请求协商 QP 数，映射 doorbell | 复用队列和设备句柄。按**实际**创建的 QP 数分配状态。 |
| [`bam/include/buffer.h`](../bam/include/buffer.h) 的 `createDma()` / `createBuffer()`、[`bam/include/page_cache.h`](../bam/include/page_cache.h) 的 `page_cache_t` | GPU DMA 映射、普通显存分配、缓存槽和 PRP 表 | SQ/CQ 和数据缓冲区沿用 DMA 映射。请求表、完成表和计数器走普通显存。 |
| [`bam/include/page_cache.h`](../bam/include/page_cache.h) 的 `access_data_async()`、`poll_async()` | 可以把提交和回收分开。提交仍可能在 `get_cid()` / `sq_enqueue()` 中等待，回收由调用线程扫描 CQ | 复用 NVMe 命令构造。把完成表登记放入提交路径，在控制器可能执行命令前完成。由专用 CQ 消费逻辑接管回收。 |
| [`bam/include/nvm_parallel_queue.h`](../bam/include/nvm_parallel_queue.h) 的 `sq_enqueue()`、`move_tail()`、`cq_poll()`、`move_head_cq()` | SQ ticket、就绪标记、连续合批发布、CQ phase 检查与 SQ 槽回收 | 首版复用 SQ 发布。抽取可复用的 phase 解析和按 `SQHD` 回收 SQ 槽的逻辑。异步模式通过 CQ head 顺序消费完成项。 |
| [`bam/include/page_cache.h`](../bam/include/page_cache.h) 的 `range_d_t::acquire_page()`、`page_cache_d_t::find_slot()` | 缓存命中、缺页合并所需的 `BUSY` 标志和引用计数。缺页线程同步读取，`find_slot()` 可能循环找槽或同步写回脏页 | 复用 range 映射和缓存元数据。拆开有界选槽、标记加载、发布结果和复制到 `dst`。第一版只选择空闲或可淘汰的干净槽。 |
| [`bam/benchmarks/iodepth-block/main.cu`](../bam/benchmarks/iodepth-block/main.cu)、[`bam/benchmarks/block/main.cu`](../bam/benchmarks/block/main.cu) | 前者先提交多条 I/O 再由原线程回收，后者保留多 lane / block leader 基线和插桩 | 用 `iodepth-block` 的循环形态搭建队列原型。正确性测试给各在途请求分配独立目标槽，并读取内容可区分的 LBA。保留已有 benchmark 作为对照。 |

## 应用接口

```cpp
ReadResult async_read_page(RangeId range, PageNo page,
                           void* dst, size_t dst_capacity);
ReadStatus check_and_load_page(ReadHandle handle);
```

这两个接口均由 GPU 线程调用。`dst` 是 GPU 可访问的目标缓冲区，`dst_capacity` 至少覆盖请求页长度。提交入口先验证 range、页号和缓冲区容量，再取得资源。

| 返回值 | 调用语义 |
| --- | --- |
| `SUCCESS` | 这一页已经复制到 `dst`。在命中路径上可从 `async_read_page()` 直接返回。 |
| `PENDING + handle` | 已接收请求，`dst` 要保持有效。该请求可能发起一次新的底层加载，也可能加入同一页正在进行的加载。 |
| `BUSY` | 当前没有足够的缓存槽、请求记录或队列资源。此次提交未接收，应用可以稍后重试。 |
| `FAILED` | 参数无效或已接收的 I/O 失败。异步错误通过 `check_and_load_page()` 返回。 |
| `INVALID_HANDLE` | 查询时找不到对应版本的请求，或该句柄已经消费。 |

`check_and_load_page()` 每次检查一次软件状态。加载未完成时返回 `PENDING`。成功时复制缓存槽到该调用者的 `dst`，完成复制后释放句柄持有的引用。失败时返回错误并释放引用。句柄只消费一次。如果接口允许多个线程并发查询同一终态句柄，需要在校验版本后原子地取得消费权。

实现可用 `ReadHandle {request_index, generation}`。请求记录保存 `dst`、关联加载记录和缓存槽引用。相同页的多个调用者各有句柄和 `dst`，共享一次底层加载。`check_and_load_page()` 凭句柄直接定位请求记录，应用线程可以在两次查询之间执行其他计算。

## 数据结构与所有权

| 资源 | 建议字段 | 生命周期 |
| --- | --- | --- |
| NVMe 命令表 | `cmd_state[sq_index][cid] = {generation, state, load_id}` | 在写 SQE 和 doorbell 前登记，由 CQ 消费者根据 `(SQID, CID)` 查找。处理该命令结果后归还 CID。 |
| 逻辑页加载记录 | `slot_index`、槽版本、尚未完成的子命令数、页级状态 | 由首次缺页建立。同页请求共用。在所需命令完成且数据可见后发布页级终态。 |
| 应用请求记录 | `generation`、`dst`、加载记录引用、消费状态 | 每个已接收调用各有一条。由应用成功复制数据或取走错误时释放。 |
| 缓存槽 | range、页号、槽版本、加载状态、引用计数 | 加载期间固定。加载结束后，只要还有应用句柄持有引用，槽位就不能淘汰。 |

- `sq_index` 是运行时索引。单控制器可以使用 QID 到数组行的映射，多控制器时还需要控制器标识。`cid` 直接索引第二维。数组长度用 `cid_count` 表示。保留 BaM 完整池时是 65,536 项，若改用较小范围，要同时限制分配器可发出的 CID。
- CID、SQ ticket、应用请求版本分别用于命令身份、SQ 环位置和句柄复用。SQ 环槽来自 ticket，CID 来自分配器，CQ 的 `SQHD` 用于回收 SQ 槽。 [NVMe CQE 字段](https://nvmexpress.org/wp-content/uploads/NVM-Express-Base-Specification-Revision-2.3-2025.08.01-Ratified.pdf#page=165)
- `generation` 在对应软件记录重新使用时递增。应用将句柄版本与请求记录版本比较。CQE 自带 SQID 和 CID，CQ warp 通过现持有的 CID 找到该命令记录。
- 软件完成记录可用 `PENDING / SUCCESS / FAILED`。CQ warp 从 CQE 解析设备状态，按需保留原始完成码供错误诊断。GPU 线程之间用同一原子状态上的 release / acquire 发布和读取结果。
- SQ 槽、CQ 槽、CID、页缓存引用和应用句柄分别回收。CQ 槽和命令 CID 的回收由完成处理推进。应用晚取结果时，由逻辑请求记录和缓存引用保护数据。

## 提交与完成路径

### 提交

1. 命中可读页时取得槽引用，复制到 `dst`，释放引用并返回 `SUCCESS`。发现同页在加载时，登记等待者，返回该应用请求的句柄。
2. 首次缺页选取可淘汰槽，建立加载记录和槽引用。元数据锁只保护更新过程。`LOADING` 与引用计数负责跨 I/O 保护槽位。如果预计还可能因缺资源而拒绝提交，先在元数据中保留启动权，资源预约成功后再开放同页请求加入。已经交出句柄的请求必须走到终态，包括启动失败的情况，避免留下永久 `LOADING`。
3. 由 `(range, page)` 计算 LBA，从该槽的 DMA 映射取得 `PRP1`、必要的 `PRP2` 或 PRP list。SSD READ 的目标是缓存槽。应用目标 `dst` 保存在软件请求记录中。
4. 为命令取得 CID 和 SQ 资源，先初始化命令表项，再填 SQE 并发布。第一版沿用 BaM 对连续就绪 SQE 的批量发布。若接口需要提交失败立即返回 `BUSY`，将可失败的资源预约放在不可撤销的 SQ ticket 之前。已领取的 ticket 必须有明确的发布路径，避免在连续 SQ 区间中留下空洞。

### 完成

1. 第一版为每个 CQ 设置单一逻辑消费者。消费者维护逻辑 head 和预期 phase。多个 CQ 可以由同一 warp 的不同 lane 服务。对同一 CQ 使用多 lane 协作时，只有已经连续处理的区间可以推进 CQ head 并写 doorbell。
2. 用新 CQE 的 `(SQID, CID)` 找命令记录，处理命令成功或失败，并将结果计入逻辑页加载记录。按已消费的 CQE 推进 CQ head，同时按 `SQHD` 回收可用 SQ 槽。
3. 逻辑页所有相关命令均已收尾，并具备 GPU 读取所需的数据可见性后，发布页级终态。若某条子命令失败，其余可能向同一槽 DMA 的命令仍要收尾或确认排空，随后才能重用槽位。
4. `check_and_load_page()` 只负责观察终态和取结果。CQ 的推进不依赖应用调用该接口。应用收尾时应消费所有已接收的句柄，便于确认缓存引用都已归还。

### 数据可见性和运行进展

**DMA 可见性是首个正确性验收点。** 现有 `read_data()` 在主 CQE 之后通过 `enqueue_second()` 协调附加 READ。该函数同步等待，迁移时要拆成可推进的阶段，让 CQ 服务继续处理完成。保留原有一致性机制的适用条件，并用真实平台验证何时可读。如果沿用主 READ 的 CID 发附加 READ，在两条命令之间保持占用，并在发布附加命令前更新表项。附加 I/O 需要在普通请求满载时仍有推进机会，例如预留提交额度。GPU 软件状态的 release / acquire 只负责完成记录的交接。 [BaM 一致性设计 §4.4](https://arxiv.org/pdf/2203.04910#page=7) · [NVIDIA GPUDirect RDMA 内存顺序](https://docs.nvidia.com/cuda/gpudirect-rdma/#synchronization-and-memory-ordering)

**CQ 服务必须能在生产者等待期间运行。** 原型优先选择单 kernel 内有明确驻留预算的生产者和服务角色，或其他能验证进展的部署。若使用两个 stream 中的 kernel，需在目标 GPU 上证明高占用下服务仍能运行，并验证停止条件。停止时先结束接收，再排空在途命令，随后释放 GPU 队列和 DMA 映射。SwarmIO 已有基于控制器状态的故障排空入口，可用于联调。 [现有停止路径](../bam/benchmarks/block/main.cu) · [CUDA 并发执行说明](https://docs.nvidia.com/cuda/archive/12.3.0/pdf/CUDA_C_Programming_Guide.pdf#page=63)

## 交付顺序

| 阶段 | 改动 | 验收 |
| --- | --- | --- |
| **1. 集中 CQ 原型** | 新增实验入口。以预分配 DMA 槽为目标，沿用现有 SQ 发布，建立命令表、单一 CQ 消费逻辑和完成查询。 | 先测 1 QP，再测多 QP。确认 CQ phase 回绕、SQ 槽回收、CID 复用和错误 CQE，应用线程能在等待期间执行其他任务。 |
| **2. 读数据正确性** | 将 BaM 的附加 READ 协调拆成异步阶段，补齐资源饱和和停止排空路径。 | 用已知数据逐页比对，覆盖不同 LBA、槽复用、高并发、错误返回和故障退出。阶段 1 的 CQE 到达只证明命令完成，完成此阶段后才对应用发布可读。 |
| **3. 页缓存与接口** | 接入 `async_read_page()` 和 `check_and_load_page()`，支持命中、缺页、同页并发合并、有界选槽和延迟消费。 | 同页并发只发一组底层 READ。不同 `dst` 均拿到正确数据。槽满能重试，延迟消费不会使数据被覆盖，旧句柄能被识别。 |
| **4. 专用 SQ 发布** | 将写 SQE 和发布 doorbell 拆开，由 SQ 服务处理连续就绪区间。 | 增加按批量、等待时间或排空触发的发布条件。覆盖低并发、低于阈值的尾批、就绪 ticket 存在间隙和队列回绕。 |

阶段 1–3 是可用的单 GPU 只读页接口，源码估算 **10–18 个工作日**。加入专用 SQ 和性能对照，估算 **15–27 个工作日**。先验收集中 CQ 和数据正确性，再接入页缓存和专用 SQ，可以定位每一步引入的改动与性能变化。

多 GPU 可在独立控制器上先验证每 GPU 的队列和缓存。若多 GPU 共享同一 NVMe 控制器，需要统一 admin queue、QID 分配和队列生命周期，并逐 GPU 验证 PRP、BAR1 与 PCIe 路径。当前 `Controller` 创建 admin queue 时会重置设备，共享控制器场景需从这一初始化路径拆分。 [当前控制器重置入口](../bam/src/rpc.cpp)

## 实验与验收数据

**功能测试**至少记录发出的物理命令数、消费的 CQE 数、仍占用的 CID 数和缓存引用数。正常排空后应无未归还资源。重点覆盖以下场景。

- 用小 SQ/CQ 连续运行多轮，覆盖 ring 回绕和 CID 复用，同时区分正常 READ 与 BaM 附加 READ。
- 同一页高并发缺页和不同页竞争有限槽位。用可区分的内容校验不同 `dst`，让一部分请求延迟调用 `check_and_load_page()`。
- 资源不足时观察 `BUSY` 与后续重试。验证已接收请求继续推进、重复完成不会触发重复归还、错误路径不会提前释放 DMA 目标。
- 专用 SQ 路径测试低负载及时发布、队列满、退出时尚未凑够一批以及 producer/CQ 服务共同运行的进展。

**性能对照**按原 BaM 同步、已有每线程多在途、集中 CQ、集中 CQ 加专用 SQ 顺序测量。对照尽量固定 LBA 序列、I/O 大小、实际 QP、队列深度、逻辑并发和数据复制语义。当前块级 benchmark 直接发物理 READ，缓存实验另用相同命中率和 `dst` 复制行为做对照。

沿用 4 KiB、QD 512，并保留 1 QP 和 32 QP 的对照。32 QP 的已有 block leader 数据是控制组：1,024 / 4,096 提交者的 SQ 发布等待 P95 约为 112 / 330 µs，平均 SQE 每 doorbell 约为 6.84 / 7.82。这组数据适合检验专用 SQ 服务的**发布等待**与**小批量次数**。批量阈值 32 可以作为实验点，测试时同时记录实际生效的提前发布或超时条件。

- 用无插桩构建测吞吐。诊断构建记录每个应用请求的完成等待、CID 占用峰值、`BUSY`、SQ 发布等待、SQ/CQ doorbell 次数和平均批量。
- 集中 CQ 的统计使用**服务端总 CQE 检查数、空轮询次数、处理完成数**，另记应用查询次数。原 BaM 的 `cq_poll_ns` 包含设备等待，报告时保留其口径。专用 SQ 的 GPU 写入计时沿用现有 `--io_profile_mmio=true` 的指标定义。
- 交付给下一位开发者或实验者时，记录 Git 提交、编译选项、GPU/控制器、队列实际数量、请求形态、运行命令和失败日志。源码、主机模拟和 GPU+设备实测分别记录验证结果。

### 控制组复测命令

在服务器的 `SwarmIO/bam` 目录，使用已有的 `BAM_IO_PROFILE=ON` 构建。先确认 `/dev/libnvm0` 对应当前实验用的 SwarmIO 实例。以下是 **1,024 个 block leader、32 QP** 的单次复测命令。

```bash
cmake --build build-profile-cuda13 --target block-benchmark-module --parallel

out="$PWD/results/async-io-baseline-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$out"
sudo env BAM_SWARMIO_FAULT_EXIT=1 build-profile-cuda13/bin/nvm-block-bench \
  --gpu=0 --n_ctrls=1 --random=true --access_type=0 \
  --block_leader=true --blk_size=64 --threads=65536 --reqs=128 \
  --num_queues=32 --queue_depth=512 --page_size=4096 --pages=4096 \
  --num_blks=65536 --io_profile_skip=32 --io_profile_stride=8 \
  --io_profile_tickets=8192 --io_profile_prefix="$out/leader-n1024-q32"
```

测单次 MMIO 写入耗时时加 `--io_profile_mmio=true`，对应 checkout 需包含该插桩。测吞吐时换用 `BAM_IO_PROFILE=OFF` 的构建和同一组负载参数，省略 `--io_profile_*` 选项。
