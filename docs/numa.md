# NUMA 访存实验与鲲鹏校准

用同一条指令流比较本地内存、同插槽另一节点和跨插槽内存，先固定模拟核心的位置，再改变物理页的归属。即使只模拟一个核心，也可以配置多个内存节点。默认关闭 NUMA，原有配置继续使用一个内存后端。

若工作集命中私有缓存，但多个核心交替写同一行，可再启用[缓存一致性时序](coherence.md)。两者复用核心到节点的映射，核间传输与 LLC 到内存的请求分别计时和统计。

## 快速对照

在 Linux 上按[编译说明](../README.md#quickstart)构建默认单核版本。从仓库根目录执行以下命令即可跑通四组实验。示例用自带的合成 v2 记录检查路由。回放 ARM64 应用时，把 `trace` 换成转换后的文件，并按需要在 NUMA 配置前加载 `--config configs/kunpeng.toml`。

```bash
set -e
out=$(mktemp -d)
trace="$out/demo.v2"
python3 test/ramulator2/generate_trace.py --instructions 4096 --output "$trace"
for node in 0 1 2 3; do
  bin/champsim --trace-version 2 -w 0 --no-repeat \
    --config configs/kunpeng-numa.toml \
    --set numa.cpu_to_node=0 --set numa.memory_policy=fixed \
    --set numa.fixed_node="$node" --set vmem.randomization=false \
    --toml "$out/node$node.toml" -- "$trace"
done
python3 - "$out" <<'PY'
import sys, tomllib
from pathlib import Path
for path in sorted(Path(sys.argv[1]).glob('node*.toml')):
    run = tomllib.loads(path.read_text())
    roi = run['phase']['simulation']['roi']
    core, numa = roi['core']['cpu0'], roi['numa']
    print(path.stem, core['instructions'], core['cycles'],
          numa['local_requests'], numa['remote_requests'])
    assert run['meta']['trace_reopens']['cpu0'] == 0
    assert numa['remote_requests' if path.stem == 'node0' else 'local_requests'] == 0
PY
```

在相同拓扑下比较各节点。打开 NUMA 会同时改变内存容量、物理页布局及控制器数量，直接拿关闭时的周期数做本地基线，会把这些因素混到远端开销中。若所有工作数据已命中缓存，测量窗口内可以没有内存请求。

## 配置与页归属

设置 `[numa]` 表，或用 `--set numa.键=值`。配置系统沿用标量语法，列表和矩阵用带引号的字符串，命令行中的分号需要用引号保护。

| 键 | 默认值 | 含义 |
|---|---|---|
| `enabled` | `false` | 启用节点路由和独立控制器 |
| `nodes` | `2` | 1 到 64 个内存节点，编号从 0 开始 |
| `cpu_to_node` | `""` | 默认按模拟核心编号对节点数取模。双核可设 `"0,2"`，每个核心对应一个节点 |
| `memory_policy` | `"first_touch"` | 物理页放置策略，见下文 |
| `fixed_node` | `0` | 固定放置时优先使用的内存节点 |
| `controller_latency_ns` | `0` | 本地与远端共用的控制器路径额外时间。每个被接收的内存事务计算一次，单位 ns，范围 0 至 1,000,000。预热时不计时，不占用链路或 DRAM 数据总线 |
| `remote_latency_ns` | `0` | 未指定矩阵时，所有非本地请求的额外延迟，单位 ns |
| `extra_latency_ns` | `""` | 非空时覆盖统一延迟。行是发起节点，列是内存节点。例如 `"0,28;30,0"`。对角线为 0，每项为 0 到 1,000,000 的整数 |
| `bandwidth_mbps` | `0` | 每条有向数据链路的上限，单位为十进制 **MB/s**。0 表示不限速，DRAM 时序仍生效 |
| `queue_size` | `64` | 每个 LLC 出口队列和每个节点的路由缓冲上限，单位为缓存行事务，范围 1 到 1,048,576 |

- `first_touch` 按第一个到达内存路由器的请求所在节点放置页。预取和页表遍历也能触发放置。这个时刻和 Linux 分配页的时刻可能不同。
- `fixed` 优先放在指定节点。上述两种策略在节点用满后，按编号循环寻找下一个有空闲页框的节点。节点内按首次到达顺序分配紧凑页框。
- `interleave` 按物理页号轮转分配，节点号等于页号对节点数取模。
- `contiguous` 按物理地址连续等分，每段大小是一个节点的容量。

同一物理页在不同核心和预热、测量阶段保持相同归属。QEMU 给出客体物理地址，无法据此还原宿主机上某个进程当时的页放置。模型使用全局物理地址访问共享缓存，在内存控制器入口转换成节点内地址，返回时恢复全局地址。多核共享数据须使用同一次客体运行的各核记录，另见[物理地址隔离](arm64-trace-sharing.md)。

## 控制器、链路和统计

每个节点独立实例化相同配置的内存后端，拥有自己的请求队列、行缓冲和 DRAM 时序。总容量为节点数乘单节点容量，`pmem.channels` 表示**每个节点**的通道数。可选 Ramulator 2 构建使用同一配置为每个节点创建独立实例。

仅对共享 LLC 实际下发的事务计费。合并的未命中共享一次下发，脏行回写按最后写入 LLC 的核心归属。每个跨节点事务预留一条缓存行的传输时间，读数据占用内存到发起方的链路，写数据占用反方向的链路。两个方向独立，链路忙时等待前一个事务的传输结束。额外延迟、排队和序列化时间统一在控制器接收前收取，以内存时钟调度。快速预热保留页归属，跳过额外时延与链路排队。

例如 `--set numa.bandwidth_mbps=8000` 使一条 64 B 数据占用链路 8 ns。只研究传播延迟时保留默认值 0。用实测远端减本地的差值时，差值已经包含当次传输开销，另加带宽限制应作为独立敏感性实验。

在 TOML 的 `phase.simulation.roi.numa` 下查看以下字段。

| 字段 | 如何解读 |
|---|---|
| `local_requests`、`remote_requests` | 从 LLC 进入路由器的本地和远端事务数，含取指、数据、页表、预取及回写 |
| `queue_full_cycles` | 因节点缓冲已满而阻塞入口的内存时钟周期数，同一周期只计一次 |
| `memory_cycles` | 当前统计区间的内存时钟周期数，含空闲周期 |
| `node0.to_node2.reads`、`writes` | 由节点 0 发起、目标为节点 2 的读、写事务数 |
| `outstanding_read_cycles`、`read_active_cycles` | 路径上每个内存周期末的在途读数之和，以及其中至少有一个在途读的周期数 |
| `read_mlp`、`active_read_mlp` | 平均读并行度和读活跃期间的平均并行度。用 `outstanding_read_cycles` 分别除以 `memory_cycles` 和 `read_active_cycles`，分母为零时返回 0 |
| `peak_outstanding_reads` | 该路径在内存周期末观测到的最大在途读数 |
| `read_bytes`、`write_bytes` | 上述路径的缓存行传输字节数 |
| `controller_latency_ps` | 该路径累计的控制器额外时间，单位 ps。计时区间内应等于读写事务总数乘以 `controller_latency_ns × 1000` |
| `extra_latency_ps`、`serialization_ps`、`queue_delay_ps` | 该路径的额外时延、数据传输和链路排队时间总量，单位 ps。多个请求可以并行，不能将其总和直接当作 CPU 停顿时间 |

读并行度按 LLC 合并后需要回复的读事务计算。从路由器接收算到控制器返回，包含链路等待、控制器路径和 DRAM 服务。同周期接收并返回的请求、无需回复的预取和回写均不占在途读周期。跨阶段的请求只计算落在本阶段的在途周期，`reads` 则只在接收时加一。多个核位于同一节点时按源节点合计。比较不同放置时，应结合读请求数和活跃周期，避免将缓存命中导致的平均并行度降低解释为并发能力不足。

原生内存统计中的 `dram.channelN.name` 标明节点及通道。Ramulator 2 的适配器计数按节点求和，原始数据按 `nodeN` 分组。使用极慢链路或强依赖访存负载时，可适当加大 `sim.livelock_period`，避免极低 IPC 触发检查。显式配置的 `sim.deadlock_cycle` 仍优先于自动计算的保护窗口。

## 鲲鹏四节点实测

本次机器有两个插槽，每个插槽两个 NUMA 节点。节点 0、1 位于同一插槽，节点 2、3 位于另一插槽。每个源节点各选一个逻辑 CPU，单线程串行测量全部 16 个节点对。每组缓冲区 128 MiB，按 128 字节间距构造随机依赖链。每次测量前后检查 CPU 和页归属，每组取 5 次的中位数。下表给出每次依赖读取的耗时，单位 ns。

| 发起节点 | 内存 0 | 内存 1 | 内存 2 | 内存 3 |
|---|---:|---:|---:|---:|
| 0 | 122.151 | 142.528 | 230.108 | 255.169 |
| 1 | 145.759 | 121.326 | 253.104 | 277.808 |
| 2 | 231.580 | 249.952 | 121.806 | 146.560 |
| 3 | 254.386 | 278.156 | 145.292 | 124.135 |

[测量汇总](kunpeng-numa.csv)记录了各方向相对本地的差值和单线程顺序读取吞吐。用 `python3 tools/numa/overlay.py docs/kunpeng-numa.csv --controller-latency-ns 40` 可复算[延迟配置](../configs/kunpeng-numa.toml)。40 ns 来自[独立的大工作集冷读校准](kunpeng-memory/README.md)，矩阵只描述相对本地的差值。更换机器后请按[测量指南](../tools/numa/README.md)重新采样。共享服务器的系统负载会影响时延，单线程读吞吐不能代表互连峰值。

在同一份[查询程序](kunpeng.md#independent-results)的 585,847 条 ARM64 用户态指令上，用 P0 版 4 GHz 鲲鹏配置冷启动回放，模拟核位于节点 0。四次固定放置均有 4,110 个内存事务。

| 页放置位置 | 模拟周期数 | 本地请求 | 远端请求 |
|---|---:|---:|---:|
| 节点 0 | 340,976 | 4,110 | 0 |
| 节点 1 | 399,381 | 0 | 4,110 |
| 节点 2 | 651,229 | 0 | 4,110 |
| 节点 3 | 721,364 | 0 | 4,110 |

固定在节点 2 并把链路限制为 8,000 MB/s 后，模拟得到 694,939 周期。上述周期用于检查路由和参数响应。后续在鲲鹏 CPU 44 上对 Query 和 DEFLATE 分别验证了四种放置。Query 从节点 0 改为节点 3 后，真机周期增加 2.62%，冷回放增加 111.56%。详见[四节点实测和复现步骤](kunpeng-p0/README.md#四节点业务对照)及[带宽测量](../tools/bandwidth/README.md)。

## 匹配计时前的缓存状态

[四节点对照工具](../tools/arm64-experiments/numa_sweep.py)同时报告 `cold`、`warm` 和 `prepared`。Query 按五个初始化数组恢复 L2，DEFLATE 复用计时前的一次完整预热。输出 `summary.csv` 中的 `state_source` 标明初态来源，`slowdown_error_pp` 给出相对本地节点的周期增幅误差。未选择本地节点时相对指标留空。使用 `--no-prepared` 可只运行前两种模式。

单核回放可指定 `--set cache.cpu0_l2c.prime_lines=/absolute/path/prime-lines.txt`，文件每行一个带 `0x` 前缀的对齐物理行地址，按准备阶段首次写入的顺序排列。需要打开 trace 物理地址、设置 `vmem.synthetic_base`，并使用按物理地址工作的非理想 L2。初始化时装入有效脏行并更新替换状态，不产生测量期请求。重复、越界、未对齐或超过组相联度的输入会报错。回放统计文件时需保留此清单。该功能只适合已知准备阶段且数据能留在 L2 的场景。

本轮 Query 从节点 0 移至节点 3 时，按准备状态回放的周期增幅为 2.21%。详见[时钟、初态和绝对误差](kunpeng-accuracy/README.md#四节点内存放置)。模型保留共享 LLC，不模拟分布式末级缓存、Hydra 的实际路由和共享链路拓扑、完整一致性协议、操作系统迁页或 SMT。
