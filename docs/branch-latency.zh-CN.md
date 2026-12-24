# 单 DSA 的 512 B 随机读延迟扫描

在 Linux 服务器的 SwarmIO 根目录执行。脚本依赖现有 script/baseline 目录。使用两个分支各自的本地提交，没有本地分支时读取 origin 对应的远程跟踪引用。不会 fetch、切换分支、安装模块或修改当前 BaM。请先核对 plan 输出的提交。

## 构建

需要运行内核的 build 目录、gcc-12、匹配的 IDXD 私有头、GNU getopt、bc、CUDA 和可用的 BaM libnvm.ko。详见 [构建说明](build-bam-swarmio.zh-CN.md)。bench-build 只编译测试程序，要求本地 bam 仓库包含 2a08f65。默认 CUDA 架构为 120，其他架构可通过 CMAKE_ARGS 指定。

```bash
tool=script/baseline/branch_latency.py
python3 "$tool" plan
# 如未自动找到，先设置 IDXD_INCLUDE 指向匹配内核源码的 drivers/dma/idxd
python3 "$tool" build
python3 "$tool" bench-build
```

每次构建都保留独立目录和 compile.log。成功后更新 results/branch-latency/ 下各分支的 current 链接，模块在 current/source/swarmio.ko，构建参数和源码摘要在 current/build.json。不要在一次扫描中途重新构建。原 scripts/load.sh 仍按系统模块名加载，隔离版本请使用本工具。

## 启动和扫描

仅在预留内存、CPU 和 DSA 与配置匹配的空闲测试机上加载。默认预留从 4 GiB 开始的 24 GiB，CPU 8–15。若不同，使用 --config 指定服务器已验证的完整配置文件，仅使用其中的 [load] 段。读 FTL 配置保持 preload=existing。两分支的内核模块均名为 swarmio，同一时间只加载一个。

```bash
# 已有实例时先按下节排空和卸载。以下命令使用论文基线参数。
sudo python3 "$tool" load v2-baseline --paper
cat /proc/swarmio/read_times
lspci -Dnn -s 0001:10:00.0
# 仅确认该地址为闲置 SwarmIO 虚拟设备 0c51:0110 且没有挂载、占用后绑定
sudo bash scripts/load_bam.sh 0001:10:00.0
sudo python3 "$tool" sweep --repeat 1 --ops 1048576 --ns 5000
sudo python3 "$tool" sweep
```

--paper 将目标设置为 80 MIOPS，DMA batch 32、WQ 2,30、worker 描述符 30。省略时使用分支配置，baseline 默认 40 MIOPS，batch 16、WQ 2,32、worker 描述符 32，四组共需 136 个 WQ 条目，须核对硬件上限。两套参数不要混在一条曲线中。若原始实验使用其他参数，请按原配置复测。

扫描只支持原版 baseline、8 个调度实例、512 B 单元、单 DSA 双 DMA 路径和绑定到上述虚拟设备的 /dev/libnvm0。默认 GPU 0、65536 线程、128 QP、QD 512、128 MiB 缓存、每轮 67108864 个主读。用 --gpu、--threads、--qps、--qd、--ops 对齐历史负载。--binary 可指定兼容 benchmark_result 输出的现有测试程序。单个线程配置的结果只代表该负载，建议在历史峰值配置及较低并发下分别扫描。

每轮包含 50 μs 对照。默认另测 100、25、10、5、2、1 μs，首轮从对照开始，后续轮次打乱顺序。--ns 接受以空格分隔的纳秒值。测试间隙写入 /proc/swarmio/read_times，第一列保持不变，第二列等于目标纳秒数减第一列。/sys/module 下的加载参数不会同步更新。请独占测试设备。正常结束和可恢复异常会尝试恢复原值，强制终止后核对 run.json 中 original_read_times 和 proc 实值。

结果位于 results/branch-latency/run-*/。trials.csv 区分主请求吞吐和包含额外读的 NVMe 吞吐估算；summary.csv 按目标延迟汇总主请求 MIOPS 中位数、范围及相对 50 μs 的变化百分比。先检查重复测量波动，再判断是否提升。

## 切换到读 FTL

停止所有应用，确认无在途访问。以下适用于仅由此测试使用 libnvm 的机器，若未绑定 BaM 则省略第二行。不要卸载其他应用正在使用的 libnvm。

```bash
sudo bash scripts/load.sh --prepare-unload
sudo bash scripts/load_bam.sh -u --no-rebind 0001:10:00.0
sudo rmmod swarmio
sudo python3 "$tool" load v2-readftl --paper
cat /sys/module/swarmio/parameters/model_type
```

读 FTL 下 --paper 只覆盖 DMA 相关设置，FTL 自身控制时序。需要 GPU 访问时重新核实 BDF 并绑定。切回 baseline 同样先排空卸载。
