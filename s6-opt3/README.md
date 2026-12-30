# SwarmIO Stage2 Opt3 s6 自动化

本目录是 `v2-readftl-stage2-opt3` 的构建、加载和测试脚本。它从当前分支
`HEAD` 用 `git archive` 导出源码，不直接编译工作树；构建和结果 JSON 记录
实际提交。基准提交固定为 `1df5e3ca6c0244378a64d832a786fa78e684ab30`。
所有硬件动作都需要用户显式运行，不包含自动测试数据覆盖。

## 目录

- `go.py`：构建、参数回读、绑定、冒烟和正式 BaM 测试。
- `setup.sh`：普通用户切换到 Opt3 分支后构建或跑离线测试。
- `s6-149/`：沿用已服务器验证的 6.8.0-149 配置和 `s6_bam_readftl.py`
  读取工具。新版本没有改变内核 ABI 或 BaM 二进制。

## 普通用户先构建

```bash
cd ~/SwarmIO
bash s6-opt3/setup.sh build
python3 -B s6-opt3/go.py plan
python3 -B s6-opt3/go.py test
```

`build` 会先在临时目录运行 `test_read_ftl.py`，再编译模块并用
`modinfo` 核对原有和 Opt2/Opt3 模块参数。

## 加载与回读

加载会拒绝旧实例未卸载、参数不匹配、内核/驱动不匹配和受保护内存区间
不一致。所有 Opt2/Opt3 参数由 `scripts/read_ftl_ablation.py` 的 profile 生成，
加载后逐项从 `/proc/swarmio/read_ftl` 回读。主要消融 profile：

```bash
sudo python3 -B s6-opt3/go.py load local4 --serial-channels --measure-runtime
sudo python3 -B s6-opt3/go.py load local4_fastpath --serial-channels --measure-runtime
sudo python3 -B s6-opt3/go.py load local4_batch --serial-channels --measure-runtime
sudo python3 -B s6-opt3/go.py load local4_pcie_batch --serial-channels --measure-runtime
sudo python3 -B s6-opt3/go.py load local4_opt3_all --serial-channels --measure-runtime
sudo python3 -B s6-opt3/go.py load event --measure-runtime
```

`local1` 是单线程 Channel 状态对照；`local4` 是 4 个 Worker 的静态分区；
`local4_stage2` 同时打开 Ready First、回填、pending/output 合并、流水线和
命令阶段。正式吞吐对比关闭 `--measure-runtime`，先预热再重复至少 3 轮。

需要定位 CPU 热点时，可额外加 `--profile-events` 打开 `event_profile=1`。
它记录接纳、堆、事件转换、仲裁、提交、发布、归并和 Worker 等待的分段
累计时间与调用次数，和 `--measure-runtime` 独立，但两者都会引入读钟
开销，不能用于正式吞吐比较。`detach_ns` 在 Channel-local 路径仍为 0；
应看 `profile_admit_ns`、`profile_transition_ns`、`profile_merge_ns` 和
`profile_wait_ns`。

```bash
sudo python3 -B s6-opt3/go.py load local4_opt3_all --measure-runtime --profile-events
```

`channel_local` 只允许关闭 Stage4 数据缓存、填充合并、映射缓存和 DRAM
计时；`enable_single_page_fastpath`、`enable_event_batch`、`enable_pcie_batch`、`completion_mode` 和 Opt3 审计开关可以分别打开。`event_workers=0` 在 local 模式下自动
取服务单元的实际 Worker 总数；本服务器为 4。

## 绑定与运行

```bash
sudo python3 -B s6-opt3/go.py bind
sudo python3 -B s6-opt3/go.py bench --threads 4096 --reqs 16
sudo python3 -B s6-opt3/go.py bench
cat /proc/swarmio/read_ftl
```

结果默认保存在 `s6-results/v2-readftl-stage2-opt3/`，包含
`load.conf`、`command.txt`、`before.txt`、`after.txt`、`summary.json`、
`bam.log` 和 `kernel.log`。`summary.json` 的 `commit` 为本次实际构建提交，
并记录模块与 BaM 的 SHA256。比较前必须确认同一映射、数据前缀、映射表面积
和预加载条件；不要为追求数值修改 NAND 参数、丢弃请求或删除事件等待。

## 卸载边界

必须先让实验设备独占、无其他 I/O 和其他 libnvm 使用者，再按既有顺序
排空卸载。生产者和 Worker 未停止时不要复用旧 target，也不要跨 reset
保留旧指针。服务器硬件测试和正式结果由用户负责。

## Opt3 新增 profile

`local4_opt3_*` 分别打开审计报告的私有完成流、有序归并、批量回收、有序 LOOKUP、本地统计、快速轮询和跨 ready PCIe 合批；`local4_opt3_all` 叠加全部开关。`shared_sort` 是 Opt2 对照。所有 Opt3 开关均可独立关闭。
