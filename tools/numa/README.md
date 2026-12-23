# Linux NUMA 访存测量

在目标机器上固定一个逻辑 CPU，分别把同一组数据放在不同内存节点。用单线程随机依赖读取估计延迟差，用连续读取观察该线程的吞吐。只需 Linux、Python 3.8+ 和 C 编译器，不需要 root、libnuma 或额外的 Python 包。

## 运行

在仓库根目录执行。输出目录须为新目录，父目录须已存在。

```bash
# 小规模试跑，检查节点和权限
python3 tools/numa/measure.py -o numa-smoke --mib 8 --samples 1

# 默认每个可用节点选一个允许的 CPU，串行测量全部可用内存节点
python3 tools/numa/measure.py -o numa-run

# 指定允许使用的 CPU 和内存节点，按本机拓扑替换示例编号
python3 tools/numa/measure.py -o numa-pairs --cpus 0,32 --nodes 0,1 --mib 128 --samples 3
```

共享机器上请用 `--cpus` 和 `--nodes` 限定测试资源。脚本调低自身调度优先级，每次只运行一个探针，绑核与内存策略仅影响子进程。每组使用同一块缓冲区，默认 128 MiB，可选 8–512 MiB。每组先预热一轮，再记录 1–9 轮，默认 3 轮。CPU 和节点各最多选 16 个。`--timeout` 为编译和测量的总秒数上限，默认 180，最多 600。所有编译临时文件都放在输出目录内。

## 校验与解释

- 通过 `sched_setaffinity` 绑核，`mbind` 绑定内存。若内核禁用或拒绝 `mbind`，且目标节点有允许使用的 CPU，则由该节点的 CPU 首次写入，再切回测量 CPU。探针在预热前和每轮后核对当前 CPU、所属节点以及 `/proc/self/numa_maps` 中全部缓冲页的归属。快照缺页时等待 20 ms 再查一次。仍未覆盖所有页或发现跨节点放置时立即失败。
- `topology.json` 保存内核、页大小、节点 CPU 列表、可用资源、节点距离、测量组合与探针源码摘要。节点距离是相对指标，不能直接当作纳秒。
- `samples.csv` 记录页面放置方法、校验页数、两段计时、读取量和校验值。探针每 128 字节放一个索引，用固定种子的 Sattolo 洗牌生成覆盖整个缓冲区的单环。每轮先遍历一圈，下一次读取依赖上次结果，再顺序读取全部 64 位字并校验总和。
- `summary.csv` 按 CPU 和目标节点给出中位数。`latency_ns` 为每次依赖读取的纳秒数。`delta_ns` 为同一 CPU 访问目标与本地内存的中位数之差，无本地样本时留空。负差值可能来自缓存或系统噪声，需复测。`read_gb_s` 是单线程读有效字节数除以耗时（十进制 GB/s），不能用作互连或内存控制器的峰值带宽。

实际延迟包含地址翻译、缓存、调度和内存访问的影响。小缓冲区可能全部命中缓存。用于拟合前，应选明显大于相关缓存容量的工作集，在机器低负载时复测。QEMU 记录的是客体物理地址，仿真实验还要明确指定页归属，不能从该地址推断宿主节点。

## 生成仿真延迟配置

```bash
python3 tools/numa/overlay.py numa-run/summary.csv > numa-run/latency.toml
```

节点编号须从 0 连续编号，且每个源节点只用一个固定 CPU 测量所有目标节点。脚本按源节点排各行、目标节点排各列，将 `delta_ns` 四舍五入到整数纳秒。负数、缺失或重复的节点对都会导致转换失败。默认输出 `[numa]` 下的 `enabled`、`nodes` 和 `extra_latency_ns`。若另有独立冷读校准，可用 `--controller-latency-ns N` 增加所有路径共同的延迟。该值不含模型已计算的 DRAM 时序和跨节点差值。复现鲲鹏配置时取 40，见[校准说明](../../docs/kunpeng-memory/README.md)。

回放时在原有配置之后加 `--config numa-run/latency.toml`，再用 `--set` 指定模拟 CPU 归属和内存放置策略。例如单核可用 `--set numa.cpu_to_node=0 --set numa.memory_policy=fixed --set numa.fixed_node=1` 将源核放在节点 0、内存放在节点 1。

运行纯 Python 回归检查可用 `python3 -B -m unittest discover -s tools/numa`。
