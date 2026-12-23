# 多核缓存一致性时序

当两个核心轮流改写同一计数器，数据可能一直留在私有缓存和共享 LLC 中。此时只看远端 DRAM 请求会漏掉大量核间交接。打开 `coherence.enabled` 后，可观察一条缓存行何时需要其他核心交出写权限、传输数据或确认失效，以及这些操作对回放周期的影响。

该选项默认关闭，保留[已有的共享写入和失效行为](arm64-trace-sharing.md)。它与 [NUMA 内存模型](numa.md) 共用核心到节点的映射，两类流量各自计时。单核构建不会产生核间事务。

## 跑一次双核对照

1. 按[构建说明](../README.md#quickstart)准备编译环境。按[双核原子测试](../tracer/qemu/converter/tests/atomics/README.md)运行 `bash tracer/qemu/converter/tests/atomics/run.sh`，将脚本打印的 `RUN=` 那一行复制到当前 shell。
2. 在仓库根目录执行以下命令。输入应来自**同一次虚拟机运行**，带有效的访存物理地址。不同虚拟机可能为无关数据分配相同的物理地址。
3. 先对比同节点、同插槽跨节点和跨插槽，再单独调整带宽。将 `--set coherence.enabled=false` 放在配置文件之后可关闭新增时序。

```bash
make -j4 CPPFLAGS=-DCHAMPSIM_CORE_COUNT=2
out=$(mktemp -d)
for nodes in 0,0 0,1 0,2; do
  bin/champsim --config configs/arm64.toml \
    --set ooo_cpu.cpu1.aarch64.enabled=true \
    --config configs/kunpeng-numa.toml --config configs/kunpeng-coherence.toml \
    --set numa.cpu_to_node="$nodes" --set numa.memory_policy=interleave \
    --set numa.bandwidth_mbps=12000 --set numa.queue_size=4 \
    --set vmem.synthetic_base=2147483648 \
    --trace-version 2 --no-repeat -w 0 -i 10000 --toml "$out/$nodes.toml" -- \
    "$RUN/shared-counter/work_vcpu0.champsim2.zst" \
    "$RUN/shared-counter/work_vcpu1.champsim2.zst"
done
grep -A15 '^\[phase.simulation.roi.coherence\]' "$out/0,2.toml"
```

`0,0` 表示两个模拟核心均在节点 0。上面的 2 GiB 合成地址起点用于此测试客体。换工作负载前先检查最高访存物理地址，按[地址分区说明](arm64-trace-sharing.md#optional-address-partition)设置。重新执行不带核心数覆盖的 `make` 即可恢复默认单核入口。

若没有采集环境，完成双核构建后也可以运行以下自检。它生成两条各含 512 次 8 字节写入的短指令流，让第二个核心依次写相同地址、同一行内相邻的 8 字节和下一行。只有第二种布局应报告伪共享候选。

```bash
CHAMPSIM_DUAL_BINARY=bin/champsim python3 -m unittest discover -s test/python -p test_coherence_cli.py
```

## 一次写入如何完成

```mermaid
flowchart TD
    A["L1D 已翻译的带物理地址的读或写"] --> B["按 64 B 物理行排队"]
    B --> C{"需要写权限？"}
    C -->|是| D["向每个其他持有核发失效请求，等确认"]
    C -->|否| E{"本核无副本且前写核仍有副本？"}
    D --> E
    E -->|是| F["从前写核传一行，使用 L1D 填充端口"]
    E -->|否| G["查询本核缓存，缺失时走 L2 和共享 LLC"]
    F --> H{"写入？"}
    G --> H
    H -->|是| I["L2 接受写入，撤销其他私有副本，向 LLC 转发"]
    H -->|否| J["返回读请求"]
    I --> K["释放该行，下个请求可继续"]
    J --> K
```

- 目录跟踪每个核 L1D 和 L2 的驻留情况、最近仍持有副本的写核以及独占权限。两个层级都有副本时只算一个共享者。最后一份私有副本被换出后，该核不再提供数据。
- 只有启用 trace 物理地址的 L1D 需求读写进入仲裁。对同一行，前一个请求完成命中或填充后才轮到后一个。等待确认时，独立行仍可利用空闲的标签端口。写队列满时重试沿用原请求。
- 本核无副本且前写核仍持有该行时，按缓存间直接传输（C2C）计时，直接填入请求方 L1D，省去向下一级取数。没有写核的干净共享行仍走原缓存层级。写入仍要经 L2 转给共享 LLC。
- 一条控制请求或确认按 8 B，数据按 64 B。取数与失效发给同一个核时共用请求，数据和确认一并返回，只收一次基础交接时延。不同核可并行响应，等最后一个响应到齐。写权限升级和此前独立的读请求分别计时。
- 控制和数据共用每个有向节点对的带宽，允许在已预订的响应之前传输能放下的短包。请求和响应各占基础时延的一半。对角线表示同节点不同物理核，也有一次交接成本。

## 配置和统计

| 参数 | 默认行为 | 可调范围 |
|---|---|---|
| `coherence.enabled` | `false` | 开启后输出全局一致性统计 |
| `coherence.store_merge_limit` | 1，禁止合并 | 每个待处理写请求可代表的普通写总数，包含第一笔。鲲鹏配置为 64 |
| `coherence.snoop_interlock` | `false` | 等待当前针对本核副本的失效确认再转发同一行的数据。鲲鹏配置为 `true` |
| `coherence.remote_forward_recovery_ns` | 0 | 只有转发遇到尚未完成的跨节点失效才增加恢复时间。鲲鹏配置取 20 ns，计入 `forward_wait_ps`，不增加链路占用或延长目录事务 |
| `coherence.handoff_ns` | 空字符串，每个节点对按 50 ns 估计 | 以分号分行、逗号分列。行为发起核节点，列为对端节点，每项 0 至 1,000,000 ns，可非对称 |
| `coherence.bandwidth_mbps` | 0，忽略传输序列化和链路排队 | 十进制 MB/s，正数启用限速。与 `numa.bandwidth_mbps` 独立 |

不开 NUMA 时全部核心在节点 0，可直接设 `--set coherence.enabled=true --set coherence.handoff_ns=52`。打开 NUMA 时方阵维度要等于 `numa.nodes`，包括没有模拟核心的节点。每个方向的基础时延与带宽由配置给出，未重建具体处理器上的互连路由。

合并仅发生在本核 L1D 上已有写请求等待权限时。要求虚拟地址、物理地址、宽度和地址空间一致，且处于同一串普通写中。完全由存储队列转发的同址读允许夹在中间。屏障、原子、设备访问、其他地址或缺少元数据都会中断合并。已经取得目录票号的请求不会被撤走。失效等待只影响正在被其他写核撤销副本的持有者。额外的 `ooo_cpu.cpu0.aarch64.store_forward_latency` 以核周期计，默认 0，在启用 ARM64 执行模型后生效。

TOML 见 `phase.simulation.roi.coherence`，JSON 见相应阶段的 `roi.coherence`，文本见 `Coherence Statistics`。目录请求按仲裁获准时刻计数，写合并和转发等待在各自发生时计数。每个阶段清零，保留缓存和目录状态。预热不收取核间延迟。若同时输出 `sim` 和 `roi`，两处为同一份阶段全局快照，不应相加。仿真以指令退休为终点，窗口边界处尚未获准的写请求可能落入下一阶段或未被统计。

| 输出 | 读法 |
|---|---|
| `read_requests`、`exclusive_requests`、`upgrades` | 需要取得共享副本的读、需要写权限的写、其中已持有副本的升级 |
| `invalidations`、`acknowledgements` | 失效目标核数及预期确认数，按一次完整事务计入 |
| `transfers`、`remote_transfers` | C2C 行数及其中跨节点的行数 |
| `combined_stores` | 等待写权限时合并到先前请求的后续写入次数 |
| `interlocked_forwards`、`forward_wait_ps` | 遇到本地失效冲突的存储转发次数和各次等待的皮秒总和。并行等待可以重叠，不能直接加到总周期 |
| `ownership_changes`、`false_sharing_candidates` | 两个不同写核交接的次数。其中前后两次写的字节范围均已知且互不重叠时记一个伪共享候选，无法据此判定源码变量的语义 |
| `control_bytes`、`data_bytes`、`remote_bytes` | 全部控制字节、全部数据字节，以及上述两者中跨节点的部分 |
| `service_ps`、`queue_delay_ps`、`line_wait_ps` | 无争用服务时间、链路争用增加的时间、等待同一行前序请求的时间。单位均为 ps，各行可重叠，不等于核心停顿周期 |

## 鲲鹏测量与回放

在一台双插槽、四节点鲲鹏服务器上，选择每个节点内两个不同物理核。节点 0、1 在一个插槽，2、3 在另一个插槽。用[绑核测量工具](../tools/coherence/README.md)轮流读写同一个原子变量，每对核测 5 组，每组预热 2,000 次再往返 50,000 次。每次往返耗时折半，取中位数并四舍五入，得到[可选配置](../configs/kunpeng-coherence.toml)中的估计值，单位 ns。

| 节点与所选逻辑 CPU | 0 | 1 | 2 | 3 |
|---|---:|---:|---:|---:|
| 0，48 和 50 | 52 | 198 | 375 | 390 |
| 1，82 和 84 | 198 | 52 | 425 | 475 |
| 2，154 和 156 | 375 | 425 | 49 | 198 |
| 3，228 和 230 | 390 | 475 | 198 | 50 |

这个测量包含轮询、原子同步和调度开销。往返折半不能区分方向，也无法单独测出取数和失效各自的成本。节点 2 和 3 之间的五个样本约为 190 至 233 ns。默认不附加带宽限制，避免将同一次传输成本重复加入。要测自己的机器，可将工具生成的 `coherence.toml` 加载在拓扑配置之后，并显式开启 `coherence.enabled`。

用一对已采集的共享计数器 trace 分别在 x86-64 和鲲鹏上回放，每核退休 10,000 条指令，未发生 trace 重开。两套构建的周期和下列统计一致。下表取两核中的较大周期数。

| 回放条件 | 模拟周期 | 核间传输行数 | 跨节点总字节 |
|---|---:|---:|---:|
| 节点 0 和 2，关闭一致性时序 | 24,199 | 不统计 | 不统计 |
| 节点 0 和 0 | 268,634 | 671 | 0 |
| 节点 0 和 1 | 977,449 | 673 | 58,168 |
| 节点 0 和 2 | 1,828,779 | 673 | 58,128 |
| 节点 0 和 2，另限核间带宽 1,000 MB/s | 2,056,189 | 661 | 57,256 |

跨插槽未限速时，673 次失效对应 673 次确认，共有 287 次写所有权转移。两个核修改同一计数器，伪共享候选为 0。模拟时序会影响两条流的相对进度，所以不同配置的交接次数可以不同。重新采集时，自旋次数也可能变化。

**结果适合比较配置敏感性。** 该实现将同一行的请求串行化，以计时方式表示失效和确认，仍保留共享 LLC 及既有写入路径。它未实现完整 MESI、MOESI 或 CHI 瞬态、逐跳互连和指令缓存失效。trace 固定了控制流、自旋次数和独占写的成败。回放不会重算程序读值，也无法验证锁的正确性或 ARM 弱内存序。

上表仅验证早期共享计数器的模型行为。另一次[双核独立变量实验](kunpeng-accuracy/README.md#双核共享写)对比了真机和两版模拟器。跨插槽同一缓存行写入的周期数相对分行写入，真机为 2.12 倍，模拟从 65.48 倍降到 1.91 倍。不同节点间的差异仍有低估。
