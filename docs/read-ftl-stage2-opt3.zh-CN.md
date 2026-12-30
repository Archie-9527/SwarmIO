# 只读 FTL 阶段二 Opt3：完成流与接纳路径优化

Opt3 分支 `v2-readftl-stage2-opt3` 基于 Opt2 的 `1df5e3ca6c0244378a64d832a786fa78e684ab30`。它保留 Global 引擎、Opt2 的 `shared_sort` 完成路径和原有 Stage1/2/4 功能，只实现审计报告第 3、4 节中可验证的部分。Stage3、动态分区、专职协调核和全局窗口语义改变不在本版本范围。

## 配置开关

所有开关都是加载参数，可以独立关闭，默认保持 Opt2 行为。

| 参数 | 默认 | 作用 |
| --- | --- | --- |
| `completion_mode` | `shared_sort` | 完成记录模式：`shared_sort`（Opt2 对照）、`private_sort`（私有流 + 全局排序）、`private_merge`（私有流 + 有序归并） |
| `bulk_reclaim` | `0` | 按 Channel 整链回收 free job |
| `lookup_ordered_append` | `0` | 单调 LOOKUP 输入 O(1) 拼接；逆序回退稳定排序 |
| `local_accounting` | `0` | 用 Channel 本地统计替代逐片段共享原子 |
| `generation_fast_poll` | `0` | 已参加当前 generation 的 Worker 只读快速返回 |
| `pcie_cross_ready_batch` | `0` | 跨 ready 组累积 PCIe 发布（不拆分同一 ready 组） |

`private_*` 只支持 `event_engine=channel_local`；`generation_fast_poll`、`local_accounting`、`bulk_reclaim`、`pcie_cross_ready_batch` 也只在 Channel-local 模式加载，其他组合会被 `rftl_event_init()` 拒绝。Global 引擎行为不变。

## 正确性修复

### 退出与暂停协议

`rftl_event_quiesce()` 由控制面在设置 `stop_flag` 前调用：停止打开新窗口，但允许已经打开的窗口完成所有参与者。Worker 在暂停、故障或空 DMA 队列时仍会补齐当前窗口的参与，避免协调者等待一个不会参与的 Worker。`swarmio_resume_io()` 恢复引擎。正常故障/暂停路径使用现有 DMA 排空和线程屏障；真正取消（强制清理）仍由控制面在 DMA 安全静止后执行，本版本没有伪造成功或清除未知在途引用。

### 局部堆容量

Channel-local 每 Channel 的堆指针步长现在是 `N+2`：1 起始堆下标最多容纳 `N+1` 个可用事件（N 个片段事件加一个 COMMAND_DONE/定时器事件）。`capacity` 明确表示可用元素数，`post_heap()` 在进堆前检查容量并记录 `heap_overflow`，防止越界。

### 回放对照

`scripts/check_event_replay.py` 修正了 Channel-local 变体与自身比较的问题：局部变体现在与独立的 `control_local` 基线比较，并新增一个单字节篡改目标的负测试。历史 ABI 前缀保持不变。

## 完成模式

Opt2 的 `shared_sort` 继续作为对照。Opt3 新增：

### `private_sort`

- 在接纳时固化单片段标记，不用可能变化的 `remaining==1` 判断。
- 单片段 host 由唯一 Channel 独占，`OUTPUT_DONE` 直接追加到该 Channel 的私有完成流，不获取全局 `completion_lock`，不做共享 host 原子更新。
- 多片段 host 仍走带锁的慢链，保留最大键、`remaining` 和跨 Channel 最后完成语义。
- 窗口结束后，协调者收集所有私有流与慢链，统一按 `(ready, output_start, channel, peer_position)` 排序后发布。
- 首版仍使用排序，因此这一模式单独验证“去共享锁”的收益。

### `private_merge`

- 单片段和多片段分别形成有序流。
- 多片段慢链先排序；每个 Channel 的私有流由 Channel 内严格递增的输出事件天然有序。
- 协调者用固定小堆做最多 `num_channels + 1` 路归并，比较键仍是完整四元组，不改变同刻目标顺序。
- 只有所有参与者完成当前窗口后才消费记录；PCIe 仍逐 host 递推，不能给一组 host 相同 target。
- 全部为 512 B 单片段时，`completion_lock_calls=0`，`completion_records_private` 等于 host 完成数。

## 共享原子操作与统计

`local_accounting=1` 时，`pending/active` 和归还片段数按 Channel 本地累积，窗口边界由协调者汇总。旧 `peak_pending/peak_active` 在分区模式下仍是各 Channel 观测峰值的汇总；新增：

- `peak_pending_at_boundary`、`peak_active_at_boundary`：只在实际窗口边界采样。
- `completion_lock_calls`、`completion_records_shared/private/slow`：物理完成锁和完成流计数。
- `completion_sort_comparisons`、`completion_merge_comparisons`：两种归并算法的比较次数。
- `lookup_sort_comparisons`、`lookup_ordered_appends`、`lookup_fallback_sorts`：LOOKUP 排序与快速拼接计数。
- `ppa_lookups`、`reclaim_jobs`、`bulk_reclaims`、`pcie_lock_calls`。
- `window_start_skew_max_ns`、`window_owner_span_max_ns`、`poll_idle/opening/duplicate/participated/claim`、`coordinator_wait_spins`。
- `heap_overflow`：应始终为 0。

`event_profile=1` 才开启阶段计时；关闭时这些计时为 0。`profile_merge_ns` 现在只包围慢链排序、私有流收集和归并，不包含 `publish()`；`profile_publish_ns` 单独记录发布。各 Channel 的 transition/arbitrate/commit 计时仍是多线程累计，不能直接当作墙钟。

## 接纳路径

- `bulk_reclaim=1`：每 Channel 维护 free job 链的头、尾和长度，协调者在窗口边界做 O(Channel 数) 的整链接回，避免逐项重挂。
- `lookup_ordered_append=1`：LOOKUP 追加时维护 `(when, order)` 单调性、pending 计数和尾指针。单调时直接与历史尾拼接；逆序时回退到原稳定链表排序。不改变同一时间戳非 LOOKUP 优先于 LOOKUP 的规则。
- `generation_fast_poll=1`：已参加当前 generation 的 Worker 只读检查 generation/活动标志后直接返回；无活跃窗口和协调者时，只读检查 incoming、未来到期事件和 opening 状态，空闲/opening 轮询不获取 `local_lock`；协调者等待使用每个 Worker 的 release/acquire 完成代，不从锁内轮询 `window_pending`。有工作、窗口竞态或关闭开关时仍走完整锁协议。

## PCIe 合批

`pcie_cross_ready_batch=1` 允许在 ready 时间变化时继续累积记录，只有待发布主机数达到 `event_pcie_batch_size` 才取一次 `pcie_lock`；同一 ready 组不拆分，避免大组锁次数反而增加。`pcie_batch` 仍保留原逐 host 递推和统计。有效目标顺序和每条 host 的字节数公式不变。

## 测试与服务器工具

```bash
python3 -B -m unittest discover -s tests -p 'test_read_ftl.py' -v
python3 -B scripts/check_event_replay.py --repeat 3
python3 -B -m unittest discover -s tests -p 'test_stability.py' -v
python3 -B -m unittest discover -s tests -v
```

新增/扩展测试覆盖：

- `shared_sort`、`private_sort`、`private_merge` 在混合多页、合并、回填和流水线轨迹上逐请求 target 对照；
- 512 B 全单片段时私有模式 `completion_lock_calls=0`；
- `bulk_reclaim`、`lookup_ordered_append`、`local_accounting`、`pcie_cross` 单独开关与关闭路径对照；
- 逆序到达触发 LOOKUP 回退排序；
- N=256、非零 command 时延的本地堆容量上界；
- quiesce 阻止新窗口、恢复后补处理；
- 4 Worker 窗口组合 `private_merge`、批量回收、有序 LOOKUP、本地统计、快速轮询和 PCIe 合批，与 Global 逐请求一致；
- 回放脚本的故意篡改负测试。

服务器工具 `s6-opt3/` 从当前分支 HEAD 导出源码构建，profile 包括：

```text
local4_all                 # Opt2 shared_sort 基线
local4_opt3_private_sort
local4_opt3_private_merge
local4_opt3_bulk_reclaim
local4_opt3_lookup_ordered
local4_opt3_local_accounting
local4_opt3_fast_poll
local4_opt3_pcie_cross
local4_opt3_all
```

使用方式与 Opt2 相同：

```bash
bash s6-opt3/setup.sh build
python3 -B s6-opt3/go.py plan
sudo python3 -B s6-opt3/go.py load local4_opt3_all --measure-runtime --profile-events
sudo python3 -B s6-opt3/go.py bind
sudo python3 -B s6-opt3/go.py bench --threads 4096 --reqs 16
sudo python3 -B s6-opt3/go.py bench
cat /proc/swarmio/read_ftl
```

正式吞吐比较关闭 `--measure-runtime` 和 `--profile-events`；两者都会引入读钟开销。`s6-opt3` 会在 summary.json 中保存新旧计数、完成模式、锁次数、排序比较数和峰值边界字段。服务器 GPU/DSA 实测仍由用户负责。

## 语义边界

- 不改变 NAND、PCIe、缓存参数，不剔除请求或事件，不改变到达时间。
- `shared_sort` 保留 Opt2 路径作为实验对照；Opt3 新路径不改变 Global 缓存/Stage4 语义。
- Channel-local 继续只支持无 Stage4 数据/映射缓存反馈的组合。
- 本版本没有改变共同窗口边界，没有实现专职协调核或动态分区。
- 统计中的峰值按字段区分：累计、边界峰值、Channel 局部峰值和 Max 不能互相替代。
