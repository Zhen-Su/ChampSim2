# ARM64 单核与双核对照负载

本目录用同一份静态 ELF 在鲲鹏 Linux 上读取每个线程的 PMU 计数，并在 QEMU Linux 中标记同一段工作供采集。每个线程固定在一个 CPU 上。工作量由步数决定，不取决于线程交替顺序。

## 编译和运行

在仓库根目录执行。鲲鹏本机可把交叉编译器名换为 `gcc`。

```bash
aarch64-linux-gnu-gcc -std=c11 -O3 -Wall -Wextra -Werror -static -no-pie -pthread \
  -march=armv8-a tools/arm64-experiments/parallel/parallel.c -o parallel
sha256sum parallel
lscpu -e=CPU,NODE,SOCKET,CORE
```

调用格式为 `./parallel 模式 负载 工作CPU列表 首次触碰CPU 缓冲区KiB 步数 样本数`。以下 CPU 编号为示例，先按所用主机选择空闲且获准使用的不同物理核心。单核对照固定工作 CPU，仅改变首次触碰 CPU。双核对照保持工作集和步数不变，变更第二个工作 CPU 或写入间隔。

```bash
nice -n 15 ./parallel native chase 48 48 65536 65536 5
nice -n 15 ./parallel native chase 48 154 65536 65536 5
nice -n 15 ./parallel native chase 48,154 48 2048 32768 5
nice -n 15 ./parallel native packed 48,154 48 4 16384 5
nice -n 15 ./parallel native split 48,154 48 4 16384 5
nice -n 15 ./parallel native mix 48,154 48 4 8192 5
nice -n 15 ./parallel native lookup 48 154 65536 32768 5
nice -n 15 ./parallel native lookup 48,154 48 65536 32768 5
```

| 负载 | 每个线程的工作 | 观察重点 |
|---|---|---|
| `chase` | 共享只读随机索引链，每步依赖上一条加载，记录间隔 128 B | 内存放置和缓存容量。双核从不同记录出发 |
| `packed` | 每步读改写自己的 8 B 变量，两个变量间隔 8 B | 同一缓存行内不同字节引起的伪共享 |
| `split` | 与 packed 相同，变量间隔 128 B | 分行对照 |
| `mix` | 两次整数乘法和三次移位异或构成的依赖链 | 保留数据依赖的计算基线 |
| `lookup` | 按订单中的商品编号查询只读维度表，按价格和折扣过滤，分地区累计实付金额 | 共享读、随机索引访问及内存放置对查询耗时的影响 |

### 订单索引查询

`lookup` 是合成的业务查询内核。主线程在计时前生成商品维度表，单条记录占 8 字节。上例的 64 MiB 表含 8,388,608 条记录。每个工作线程用固定且不同的种子生成订单，每步将伪随机数的乘积高位映射到表索引，查询单价、折扣和地区。单价在 1,000 分至 49,999 分且折扣低于 20% 的订单计入金额。按件数和折扣计算实付，以百分之一分为单位累加到线程私有的 8 个地区分组。筛选用算术掩码保留相同的访存和计算步骤。

64 MiB、每线程 32,768 步时，线程 0 和 1 的校验和分别为 `4726529925287473514` 和 `888861534806452397`，更换绑定 CPU 或内存节点不会改变这两个值。单核 NUMA 对照可固定工作 CPU 48，依次把首次触碰 CPU 指向四个节点上各一个可用核。双核对照保持共享表的位置与大小不变，只调换第二个工作 CPU。表容量体现寻址范围，每个线程只读取这批订单对应的商品，不能据此认定所有访问都到达 DRAM。

### 参数与运行检查

数据缓冲区为 4 至 131072 KiB，步数为 1 至 8388608，原生样本数为 1 至 15。写入与计算负载只使用少量数据。原生模式最长运行 60 秒，只为自身线程开计数器，拒绝同一物理核的 SMT 兄弟。主线程在指定 CPU 上写入整个匿名映射，使用保护页隔离地址范围。在计时前及每轮结束后检查 `/proc/self/numa_maps` 中该映射的所有页。权限不足、页面放置不符或 PMU 计数发生复用都会返回非零状态。无需改动系统配置。

## 从采集到真机对照

需要 Python 3.11+、4 KiB 页的鲲鹏 Linux 和[采集环境](../../../docs/kunpeng.md#reproduce-the-comparison)。在仓库根目录设置 `IMAGE` 为未压缩的 4 KiB 页 ARM64 Linux 内核路径。使用前面编译的同一份 `parallel`。各阶段也可以在不同机器上执行，复制完整采集目录后再执行下一步。

```bash
set -e
tool=tools/arm64-experiments/parallel
out=$(mktemp -d)
make -C tracer/qemu plugin converter
python3 "$tool/guest.py" --kernel "$IMAGE" --binary ./parallel \
  --cores 2 --workload mix --kib 4 --steps 16384 -o "$out/mix"

# 在鲲鹏上执行，按实际拓扑替换 CPU 编号
nice -n 15 python3 "$tool/native.py" "$out/mix" --binary ./parallel \
  --cpus 44,146 --memory-cpu 44 --samples 9 -o "$out/mix-146"

# 在回放机上执行
make -j4 CPPFLAGS=-DCHAMPSIM_CORE_COUNT=2
python3 "$tool/evaluate.py" "$out/mix" "$out/mix-146" \
  --binary bin/champsim -o "$out/comparison"
cat "$out/comparison/summary.csv"
```

每一步都要给新的输出目录。可以复用一次采集，对不同的工作核、数据首次触碰核分别运行后两步。工作 CPU 的顺序与 vCPU 对应。单核实验改用 `--cores 1`、单个工作 CPU 和单核模拟器。64 MiB 长依赖链可能触发低 IPC 保护，复现实测时只对此项添加 `--livelock-period 100000000 --timeout 960`，保留超时和死锁检查。

- [guest.py](guest.py) 用两个或一个 vCPU 启动离线虚拟机，按 ROI 标记和 ASID 采集。可用 `--qemu` 指定程序，默认读取 `QEMU_AARCH64` 或使用 `qemu-system-aarch64`。遇到中断混入内核指令时，保留日志并换目录重新采集，不能裁掉中间指令拼接成一个窗口。
- [native.py](native.py) 核对 ELF 摘要，读取每个线程的 PMU。要求 3 至 15 轮，每个线程的校验和要与客体相同。采集和原生窗口的指令数允许相差至多 128 条，容纳标记和计数器边界。
- [evaluate.py](evaluate.py) 检查校验和、摘要、并发窗口、页大小及拓扑，按实测节点自动生成配置。双核启用一致性时序，回放禁止循环。是否预热由[访问模式](#区分首次与重复访问)决定。核对实际指令数、物理地址和每核输入次序后写出逐核 `cores.csv`、逐轮 `rounds.csv` 和汇总 `summary.csv`。保留原始 `stats.toml` 和日志。

汇总 IPC 用每轮总指令数除以该轮最长的线程计数周期，再对各轮取中位数。若周期的中位绝对偏差超过中位数的 10%，标记 `variable_cycles`。任一轮的共同执行时间低于总窗口的 50%，标记 `low_overlap`。这些标记用于提示复测，数据仍然保留。原生只控制数据缓冲的放置，模拟器会把全部页固定到同一节点。查看[实测对照和限制](../../../docs/kunpeng-p0/README.md)。

## 按真机批次估算 LLC 驻留

要观察不同批次的缓存状态，可用 `CHAMPSIM_PMU_LL` 版静态程序同时采集 trace 和真机计数。需要用户态 PMU 访问权限。每次运行使用新的输出目录。在仓库根目录执行，内核、采集工具和模拟器的准备方法同上。

```bash
set -e
tool=tools/arm64-experiments/parallel
out=$(mktemp -d)
aarch64-linux-gnu-gcc -std=c11 -O3 -Wall -Wextra -Werror -static -no-pie -pthread \
  -march=armv8-a -DCHAMPSIM_PMU_LL "$tool/parallel.c" -o "$out/parallel-ll"
python3 "$tool/guest.py" --kernel "$IMAGE" --binary "$out/parallel-ll" \
  --cores 1 --workload chase --kib 65536 --steps 65536 -o "$out/trace"
nice -n 15 python3 "$tool/native.py" "$out/trace" --binary "$out/parallel-ll" \
  --observe-llc --cpus 44 --memory-cpu 146 --samples 9 -o "$out/native"
for model in pressure adaptive; do
  python3 "$tool/evaluate.py" "$out/trace" "$out/native" --binary bin/champsim \
    --memory-model "$model" --livelock-period 100000000 --timeout 1750 -o "$out/$model"
done
```

已有普通版 trace 时，`native.py --binary` 仍要传采集时的原始 ELF。另传 `--llc-probe "$out/parallel-ll"` 可在主测量前后各运行一次相同负载，逐轮核对工作量、绑核、页放置和校验和。只将两次探针的末级读未命中次数带入估计。两次计数差距越大，权重越小。若原 ELF 已含末级计数，直接使用 `--observe-llc`。

注意三个指标的含义不同。

- `llc.json` 记录 Linux 已开放的 resctrl 监测组和 sysfs 共享域信息。程序不挂载文件系统、不创建监测组、不移动任务。可读时每 20 ms 尝试采样一次，计时期间最多 64 个样本。短负载可能只有前后读数。组计数可能包含其他任务，`partial` 仅反映可见子集，`unavailable` 表示无法测量。读取失败不会当成零占用。
- `batch.json` 记录估计来源、先验比例、每步未命中次数、权重和实际采用的比例。`same_run` 使用同一次执行的 PMU，`paired` 用前后两次独立探针，`consensus` 在缺测时组合两种已有估计。这里的比例描述预热数据行的保留状态。不能把它换算成其他作业占用的字节数。
- `stats.toml` 的 `phase.simulation.roi.cache.llc.occupancy` 和 JSON 的 `roi.LLC.occupancy` 记录模拟缓存的槽位总数、阶段开始和结束的有效行、脏行和页表行。脏行和页表行可能重叠。起点在预热筛选后，终点为最后一个核结束时。`summary.csv` 中的 `llc_start_pct`、`llc_end_pct` 为有效行占模拟容量的百分比。

详见[批次校准和独立复测](../../../docs/kunpeng-adaptive/README.md)。批次估计需要真机观测，适合复现已经测过的状态。只用 trace 预测未知运行时，请同时保留静态对照。

## 区分首次与重复访问

`evaluate.py` 默认用 `--memory-state auto`。这只影响本工具的并行微基准。使用仓库鲲鹏配置时，脚本按访问类型、线程所在节点、内存节点、工作集和步数匹配[独立探针](kunpeng-memory.csv)。匹配的 `chase` 和 `lookup` 预热一整轮再计时一轮。其他负载、探针未覆盖的输入和没有自备探针的自定义配置直接计时。原始 trace 保持不变。

| 选项 | 适用场景 |
|---|---|
| `--memory-state first` | 只计首轮，和真机首轮比较。匹配的标准 `lookup` 仍启用校准过的寄存器容量 |
| `--memory-state repeated` | 只跑有匹配探针的重复访问，找不到匹配时报告错误 |
| `--memory-model auto` | 默认。内置标准 64 MiB 重复读有配套末级计数时使用本批信号，旧输入保持原有行为 |
| `--memory-model adaptive` | 强制使用批次估计。仅支持已匹配的标准 64 MiB 重复读。缺少计数时以两种静态估计的均值做对照，按块筛选缓存行 |
| `--memory-model pressure` | 复现组内筛选和跨节点时延波动的静态估计，忽略本批计数 |
| `--memory-model baseline` | 复现更早的中位数估计、按块采样及固定时延 |
| `--memory-round N` | 选择探针的第 N 轮状态，N 从 2 开始，首轮用 `--memory-state first`。需要对应的探针记录 |
| `--warmup-passes N` | 手动指定预热轮数，跳过探针估计和寄存器调整。不要与 `first` 或 `repeated` 合用 |
| `--memory-probes FILE` | 换用自己的测量摘要。换机器时请重测，并核对 CPU、缓存和控制器配置 |

匹配的标准 `lookup` 使用 176 个有效重命名寄存器。这个数值只对当前索引循环做过校准。多核微基准来自同一个进程，在已设置非零 `vmem.synthetic_base` 时默认打开 `vmem.shared_page_tables`。可用 `--set vmem.shared_page_tables=false` 关闭。模拟器独立运行时默认关闭。开启后，有显式 ASID 和可验证客体物理地址的页可共享模拟页表。不同核仍各自维护 TLB 和页表遍历缓存。同一 ASID 的同一虚页出现冲突映射会中止回放。

预热要求各核记录数相等。脚本在新输出目录拼接压缩帧，检查每核实际退休指令数、完整用户区间与零次重开。`summary.csv` 记录实际选择的模式、预热轮数、两类保留比例、页表共享开关和使用的探针摘要指纹。双核先在每轮取两核周期的最大值。`native_cycles` 取所有轮次的中位数，`native_first_cycles` 为首轮周期，`native_later_cycles` 为后续轮次的中位数。

模拟器默认保留全部预热内容。部分保留要求非零预热，比例均为 0 到 100 的整数。脏行、TLB、在途事务和预测器不会被清空，取 0 仍与冷启动不同。

- `sim.warmup_retention_pct` 控制干净缓存行的保留比例。`sim.warmup_pte_retention_pct` 单独控制页表行，默认为全局比例。自动重复模式保留预热结束时仍在缓存中的页表行。
- `sim.cpu0.warmup_retention_pct`、`sim.cpu1.warmup_retention_pct` 可按填入缓存行的请求核单独设置非页表行的保留率。双核查询从同一批次的两线程计数推算。显式传入 `--set sim.warmup_retention_pct=80` 会清除脚本估计的逐核值。显式指定的逐核值仍优先。
- 默认模式匹配内置 64 MiB 重复读探针和标准配置时，脚本采用 `sim.warmup_policy=set_lru` 和[鲲鹏时延波动矩阵](../../../configs/kunpeng-jitter.toml)。`--set sim.warmup_policy=hash` 恢复按物理块号采样。`--set sim.warmup_keep_recent=true` 在每级缓存中按核保留最近访问的干净行。可用 `--set 'numa.latency_jitter_ns=0,0,0,0;0,0,0,0;0,0,0,0;0,0,0,0'` 单独关闭波动。
- 估算的驻留率已经包含真机运行时的竞争。需要研究计时阶段额外驱逐的影响时，用 `--set cache.llc.background_interval_cycles=16` 等显式设置，与默认值 0 对照。查看 `background_attempts` 和 `background_evictions` 区分采样次数与实际驱逐数。详见[缓存竞争示例](../../../docs/cache-residency.md)。
- `--memory-round` 以对应轮次的独立探针估计驻留率，仍只预热一遍。若真机样本也包含该轮，`summary.csv` 的 `native_round_cycles` 与 `round_cycle_error_pct` 给出对应轮次的对照。原有 `cycle_error_pct` 始终对比所有轮次的中位数。选择第 N 轮不会用真机第 N 轮周期校准参数。
- `summary.csv` 的 `core_retention_pct` 按 vCPU 顺序记录实际参数。`retention_pct` 为全局值。`read_mlp` 是所有路径的在途读周期总和除以内存时钟周期数。各路径的峰值、活跃时间和平均并行度在 `stats.toml` 的 `phase.simulation.roi.numa` 下。详见[统计口径](../../../docs/numa.md)与[校准验证](../../../docs/kunpeng-residency/README.md)。

需要估计保留比例时，在鲲鹏上单独编译读未命中探针，并用相同节点放置、独立步数采集。示例使用单核和本地内存，CPU 号按实际拓扑修改。另选新的输出目录，保留原始采集程序与校验文件。

```bash
set -e
tool=tools/arm64-experiments/parallel
p=$(mktemp -d)
gcc -std=c11 -O3 -Wall -Wextra -Werror -no-pie -pthread -march=armv8-a \
  -DCHAMPSIM_PMU_LL "$tool/parallel.c" -o "$p/probe"
for steps in 6144 10240; do
  nice -n 19 "$p/probe" native lookup 44 44 65536 "$steps" 9 > "$p/$steps.csv"
done
python3 "$tool/memory_profile.py" "$p/6144.csv" "$p/10240.csv" -o "$p/profile.csv"
python3 "$tool/evaluate.py" "$data/suite/smalllookup1" "$data/samples/smalllookup1-44" \
  --binary "$sim1" --memory-state repeated --memory-probes "$p/profile.csv" -o "$p/auto"

# 只应用数据行保留比例的手动对照
setting=$(python3 "$tool/residency.py" "$p/6144.csv" "$p/10240.csv")
python3 "$tool/evaluate.py" "$data/suite/smalllookup1" "$data/samples/smalllookup1-44" \
  --binary "$sim1" --warmup-passes 1 --set "$setting" --set sim.warmup_pte_retention_pct=100 -o "$p/repeat"
```

探针要求两个辅助计数器均可用。`residency.py` 要求同组文件的访问类型、工作集大小和节点放置一致。`memory_profile.py` 可混合多个放置和步数，按组匹配。单核查询通过留出完整步数验证，选择邻近步数的范围，再用预期首次触及行数和实测首轮未命中估计基准。双核仍在总未命中居中的轮次分别计算两线程降幅。新摘要的 `lookup_misses` 以空格分隔轮次、冒号分隔同轮线程。该比例是有效驻留估计，受翻译、共享资源和计数器定义影响。不要用待评分的周期反推参数。

在本文的 2.9 GHz 鲲鹏配置上，给 `memory_profile.py` 增加 `--kunpeng-latency docs/kunpeng-numa.csv`，可用独立长链测量和全驻留模拟的每步 111 周期估计大工作集依赖链的保留率。新摘要优先选择超出 LLC 容量的部分足以覆盖一次完整访问窗口的探针，至少需要两份，否则保留全部匹配探针。省略该参数时继续使用每份探针的首轮和原先的每步 96 周期估计。两种旧版摘要保持原估计方式，未记录分轮未命中的旧查询摘要不能指定轮次。

若独立的指针链已确认超过私有缓存且稳定命中 LLC，可额外给 `residency.py` 传入 `--hit-baseline N`。N 是同配置下把 `cache.llc.hit_return_latency` 置零后实测的模拟热链每步周期。此时输出两行，各用一个 `--set` 传入。大于 LLC 的链或有大量内存访问的情况不适合推算命中返回时间。参考[本次校准的适用范围](../../../docs/kunpeng-fidelity/README.md)。

## 判读结果

同一次采集的两条 trace 必须按工作线程顺序传入。比较 `packed` 和 `split` 时，两次实验的 CPU、内存节点和步数应相同。`summary.csv` 还会输出合并写次数、失效冲突导致的转发等待次数和等待皮秒数。参见[新版伪共享与 NUMA 精度对照](../../../docs/kunpeng-accuracy/README.md)。

- 每行 CSV 对应一次样本的一个工作线程。用 `worker` 对齐两个环境并逐项校验 `checksum`。计数器仅含本线程用户态活动，分支或 L1D 可选事件不可用时留空。QEMU 结果的四个 PMU 字段均留空。QEMU 中的时钟值不参与真机性能比较。
- 同一轮内，先检查原生时间窗口是否重叠。若 `min(end_ns) <= max(start_ns)`，两个线程并没有可观察的并发执行窗口。总耗时用 `max(end_ns) - min(start_ns)`。时间戳包含 PMU 开关开销，线程被抢占会拉长窗口。检查所有样本并报告波动，短窗口尤其容易受调度影响。
- 随机链初始化和重复测试会改变缓存驻留。即使分配 64 MiB，走过的记录也可能命中缓存。请结合缓存缺失、访存流量及每步周期判断放置的实际影响。不要用整个缓冲区大小除以时间估算带宽。
- 两个写入内核使用独立变量和固定次数的可观察读写，无锁也无数据竞态。回放不能还原原生交错顺序，无法推断锁竞争或同步正确性。对照时应保留真实线程的起止时间、操作数、校验和以及模拟器的所有权转移和失效统计。

`python3 -B -m unittest discover -s tools/arm64-experiments/parallel` 在 Linux 上检查参数、逐线程校验和与 CSV。非 ARM 主机仅在该自检编译期间将 ROI 标记替换为编译器屏障。
