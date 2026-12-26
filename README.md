# ChampSim2

ChampSim2 用程序执行时记录的指令流（trace）模拟处理器微架构。给定同一段程序执行过程，可以比较分支预测器、乱序执行资源、缓存和内存系统对性能的影响。

本仓库基于 [rahulbera/ChampSim2](https://github.com/rahulbera/ChampSim2) 开发。`dev` 分支集成了 ARM64（AArch64）采集、转换、回放和鲲鹏实测工具。

[编译与试跑](#quickstart) · [ARM64 使用流程](#aarch64) · [模拟器架构](#architecture) · [配置与实验](#experiments) · [读懂结果](#results) · [开发与测试](#development)

| 你的目标 | 建议从这里开始 |
| --- | --- |
| 第一次使用，还没有 trace | [用内置脚本生成测试数据](#smoke) |
| 已经有 `.champsim2.zst` | [直接回放 v2 trace](#replay) |
| 采集自己的 ARM64 程序 | [QEMU 采集与转换](#capture) |
| 对比鲲鹏真机和模拟器 | [硬件校准与独立负载验证](#kunpeng) |
| 查看校准误差和测量明细 | [共享 LLC 与分批驻留](docs/kunpeng-adaptive/README.md) · [缓存竞争、时延波动与五组回归](docs/kunpeng-pressure/README.md) · [缓存驻留与跨节点查询](docs/kunpeng-residency/README.md) · [大工作集随机访存](docs/kunpeng-memory/README.md) · [此前五组退步分析](docs/kunpeng-fidelity/README.md) · [伪共享与 NUMA 初次校准](docs/kunpeng-accuracy/README.md) · [P0 基线](docs/kunpeng-p0/README.md) |
| 比较本地、同插槽和跨插槽访存 | [NUMA 页放置、节点带宽与鲲鹏测量](docs/numa.md) |
| 研究多核共享写、核间传输和伪共享 | [缓存一致性时序与鲲鹏测量](docs/coherence.md) |
| 修改 CPU、缓存或预测器 | [架构图和代码入口](#architecture) · [选择配置方式](#configuration) |

<a id="quickstart"></a>
<a id="download-dependencies"></a>

## 1. 编译与试跑

以下命令在 **Linux、Bash** 下执行。推荐使用支持 C++17 的 GCC、GNU Make、Python 3.11+ 和 Git，并准备好 `curl`、`zip`、`unzip`、`tar`。只回放已有 trace 时，无需安装 QEMU、Capstone 或 Ramulator 2。

### 编译单核模拟器

```bash
git clone --branch dev --recurse-submodules https://github.com/Zhen-Su/ChampSim2.git
cd ChampSim2

./vcpkg/bootstrap-vcpkg.sh
./vcpkg/vcpkg install

python3 config.sh
make -j4
bin/champsim --build-info
```

已有本地仓库时，先在仓库根目录运行 `git submodule update --init --recursive` 补齐 vcpkg，再从依赖安装步骤开始。下文命令均从仓库根目录执行。

默认生成的 `bin/champsim` 模拟 **1 个核心，缓存行大小为 64 B，页大小为 4 KiB**。`config.sh` 负责发现模块并生成注册表。调整运行参数时直接使用 TOML。

<a id="smoke"></a>

### 没有 trace 时，先跑一个小例子

仓库自带的 [测试数据生成器](test/ramulator2/generate_trace.py) 只依赖 Python 标准库。它生成一段含读写操作的通用 v2 指令流，适合检查安装和统计输出，不用于评估 ARM64 性能。

```bash
out=$(mktemp -d)
python3 test/ramulator2/generate_trace.py \
  --output "$out/demo.v2" --instructions 12000

bin/champsim --trace-version 2 --no-repeat -w 1000 -i 10000 \
  --toml "$out/run.toml" -- "$out/demo.v2"

echo "统计文件保存在 $out/run.toml"
```

看到 `ChampSim completed all CPUs` 后，检查报告里的 `CPU 0 cumulative IPC`。这次运行先预热 1,000 条指令，再统计 10,000 条指令。可直接用下方命令核对结果。

> 示例文件只生成访存操作，出现 `carries no explicit branch type` 提示符合预期。请勿用这份数据评估分支预测器。

```bash
python3 - "$out/run.toml" <<'PY'
import sys, tomllib
with open(sys.argv[1], "rb") as f:
    stats = tomllib.load(f)
core = stats["phase"]["simulation"]["roi"]["core"]["cpu0"]
assert core["instructions"] == 10000
assert stats["meta"]["trace_reopens"]["cpu0"] == 0
print(f"退休指令 {core['instructions']}，周期 {core['cycles']}，IPC {core['instructions'] / core['cycles']:.4f}")
PY
```

<a id="aarch64"></a>

## 2. ARM64 使用流程

```mermaid
flowchart LR
    A["ARM64 程序"] --> B["QEMU 全系统模拟 + TCG 插件"]
    B --> C["每个 vCPU 的 raw v3 文件"]
    C --> D["raw2champsim 解码与转换"]
    D --> E["ChampSim v2 文件"]
    E --> F["ChampSim2 回放"]
    F --> G["终端报告与 TOML 统计"]
```

QEMU 在采集阶段执行程序。ChampSim2 在回放阶段根据已记录的指令、分支方向和访存地址估算周期。改变预测器或缓存可以改变模拟耗时，程序已经走过的分支路径和跨核同步结果仍由 trace 决定。

<a id="replay"></a>

### 已有 v2 文件，直接回放

将 `trace` 改为实际文件路径。下面的命令从第一条指令开始统计，直到文件结束，适合已经截取好的目标区间（ROI）。

```bash
trace=/data/arm64/capture/converted/trace_vcpu0.champsim2.zst
run=$(mktemp -d)
bin/champsim --config configs/arm64.toml --trace-version 2 \
  --no-repeat -w 0 --toml "$run/arm64.toml" -- "$trace"
echo "统计文件保存在 $run/arm64.toml"
```

| 输入 | 使用方式 |
| --- | --- |
| ChampSim v1，每条 64 B | 默认格式，可显式传 `--trace-version 1` |
| ChampSim v2，每条 512 B | 传 `--trace-version 2`。ARM64 执行时序依赖转换器写入的操作码等元数据 |
| QEMU raw v3，如 `trace_vcpu0.raw.zst` | 先转换，不能直接作为模拟器输入 |

模拟器支持未压缩文件和 `.xz`、`.gz`、`.bz2`、`.zst`。文件后缀用于选择解压方式。v1 和 v2 的记录不含自动识别版本所需的文件头，运行前要确认格式。

<a id="capture"></a>

### 从 QEMU 采集并转换

**先验证工具链。** 准备支持插件 API v4 的 `qemu-system-aarch64`（已验证 10.0.13）、与之匹配的 `qemu-plugin.h`、GLib、Capstone、zstd 和 AArch64 编译器。非 ARM64 主机可以用 `aarch64-linux-gnu-gcc`。具体安装方式见 [QEMU 工具说明](tracer/qemu/README.md#build-and-test)。

```bash
# 如果头文件不在系统安装目录，将 /usr 改为对应的 QEMU 源码或安装目录
export QEMU_PREFIX=/usr
make -C tracer/qemu e2e CHAMPSIM_BIN="$PWD/bin/champsim"
```

这条命令在 QEMU 中执行裸机微基准，无需 Linux 磁盘镜像。默认采集 20,000 条指令，检查转换结果并试跑单核模拟器。末尾 `TRACE=` 给出文件路径，可用它重新运行上面的 ARM64 配置。

**采集真实程序。** 按 [Linux 客体采集步骤](tracer/qemu/README.md#capture-a-linux-workload) 生成启动脚本并运行工作负载。能修改程序源码时，用 [ROI 标记](tracer/qemu/scripts/capture-kit/champsim_roi.h) 包围目标代码，启动时选择 `ROI=markers`。建议将工作负载固定在采集的 vCPU 上，设置 `CAPTURE_ASID=on` 记录地址空间标识（ASID）。ASID 可能被复用，不能直接当作进程号。

**已有 raw 文件。** 等 QEMU 正常退出后，对整个采集目录运行批量转换。只做这一步需要 C 编译器、Make、pkg-config、Capstone 和 zstd，无需启动虚拟机。

```bash
make -C tracer/qemu converter
capture=/data/arm64/capture
python3 tracer/qemu/scripts/convert_run.py "$capture" \
  --compression-level 3 -o "$capture/converted"
```

输出目录必须尚未存在。保留采集时的 `qemu.log` 和 `.asid` 文件，转换工具会检查日志并匹配地址空间信息。在 `converted/manifest.json` 中核对每段的文件名、记录数、解码失败数和未决分支数，然后用[上面的命令](#replay)回放对应文件。

轮转或过滤产生的片段应分别回放，避免把不连续的指令当成相邻指令。trace 可能包含访存数据，请妥善保存。

<a id="kunpeng"></a>

### 在鲲鹏上校准和验证

[通用 ARM64 配置](configs/arm64.toml) 适合作为实验起点。[鲲鹏配置](configs/kunpeng.toml) 使用一台鲲鹏服务器的 PMU（性能监控单元）测量值和 L1、L2 缓存参数。比较两者时，把上面回放命令中的配置改为 `--config configs/kunpeng.toml`，输出改为 `--toml "$run/kunpeng.toml"`，保持 trace、预热和测量窗口一致。

- 使用鲲鹏配置前，确认采用 4 KiB 页，且有效的客体 RAM 物理地址都低于配置中的 2 GiB 分界。其他地址布局请先调整 [物理地址分区](docs/arm64-trace-sharing.md#optional-address-partition)。
- [硬件校准工具](tools/arm64-calibration/README.md) 用 32 组微基准估计执行延迟和吞吐率。[独立负载验证](docs/kunpeng.md) 用同一份可执行文件对比真机和模拟器，并分开报告冷启动与预热结果。
- [共享 LLC 与分批驻留验证](docs/kunpeng-adaptive/README.md) 使用[带末级计数的程序和 `--observe-llc`](tools/arm64-experiments/parallel/README.md#按真机批次估算-llc-驻留)。本机未能读取 resctrl 占用字节数，使用同次运行的末级读未命中估计工作集驻留。冻结参数后的四批 44 项对照中，绝对周期误差中位数从 14.34% 降到 8.89%。没有这类计数的旧输入保持原有默认行为。
- [鲲鹏缓存竞争与跨节点时延报告](docs/kunpeng-pressure/README.md) 覆盖 23 组固定样本及十批复测。固定 11 组 64 MiB 负载的绝对周期误差中位数从 9.86% 降到 8.55%，冻结参数后的两批独立验证从 9.67% 升到 12.76%。跨批次效果受驻留状态影响。
- 鲲鹏配置使用 2,900 MHz 和 56 MiB 共享缓存，假设计时前已经触页。[并行评估脚本](tools/arm64-experiments/parallel/README.md#区分首次与重复访问)对匹配的标准 64 MiB 重复读启用[组内驻留](docs/cache-residency.md)和[路径时延波动](docs/numa.md#跨节点时延波动)。持续驱逐默认关闭。测量首轮加 `--memory-state first`，复现旧模型加 `--memory-model baseline`，观察指定轮次的驻留状态可用 `--memory-round 2`。
- [P0 基线与 CSV](docs/kunpeng-p0/README.md) 包含[预取与缓存缺失分析](tools/arm64-experiments/CACHE.md)、[多核配置与批量回放](tools/autochamp/README.md#kunpeng-multicore)、[单核与双核真机对照](tools/arm64-experiments/parallel/README.md)和[带宽测量](tools/bandwidth/README.md)。
- 当前模型保留默认末级缓存，尚未复现该机器的 128 B 末级缓存行。微基准拟合误差不能代表应用误差，尤其要检查缓存未命中率和预热条件。

<a id="architecture"></a>

## 3. 模拟器架构

每个模拟核心读取一条独立的 trace。下图展开一个核心，实线表示指令流或访存请求，虚线表示地址翻译请求。多核构建会复制每核私有部分，共享末级缓存和内存系统。

```mermaid
flowchart TD
    T["每核一条 trace"] --> R["解压、读记录、构造指令"]
    subgraph Core["每核私有"]
        R --> F["取指与分支预测"]
        F --> D["译码、分派与寄存器重命名"]
        D --> X["调度与乱序执行"]
        X --> ROB["ROB 按序退休"]
        X --> LSQ["加载 / 存储队列"]
        F --> I["L1I 指令缓存"]
        LSQ --> C["L1D 数据缓存"]
        I --> L2["统一 L2"]
        C --> L2
        I -.-> IT["ITLB"]
        C -.-> DT["DTLB"]
        IT -.-> ST["二级 TLB"]
        DT -.-> ST
        L2 -.-> ST
        ST -.-> PTW["页表遍历器 PTW"]
        PTW -->|读取页表项| C
    end
    C <--> DIR["可选共享目录，仲裁写权限、失效确认和核间传输"]
    DIR <--> PEER["其他核心的 L1D 和 L2"]
    L2 --> LLC["共享末级缓存 LLC"]
    LLC -->|默认| MEM["单个内存后端，legacy 或 Ramulator 2"]
    LLC -->|启用 NUMA 时| NUMA["按物理页路由，计算链路延迟与排队"]
    NUMA --> M0["节点 0 内存控制器"]
    NUMA --> M1["节点 1 至 N−1 内存控制器"]
```

**一条加载指令如何影响 IPC？** 数据就绪前，依赖它的指令需要等待，其他就绪指令仍可执行。如果一次缓存未命中持续到这条加载指令到达重排序缓冲区（ROB）头部，后续指令的退休也会受阻。因此比较预取策略时，要同时看未命中数、周期数和 IPC。

**地址翻译如何参与计时？** 即使 trace 中有物理地址，模拟器仍计算 TLB 和页表遍历时序。有效的客体物理地址用于缓存访问，缺失时使用模拟映射。多核共享数据实验应使用同一次客体运行采集的各核 trace，避免让无关程序中的相同物理地址被误判为共享数据。

**ARM64 能模拟到什么程度？** 目前支持常见 A64 指令的执行时序、访存排序和部分 SVE、SVE2、SME 寄存器依赖。多核回放可使用同一虚拟机的物理地址追踪共享行。完整的 ARM 弱内存一致性、动态 TLB 失效和混合大页仍有[建模限制](docs/arm64.md)。

**两个核心反复写同一行会等多久？** 双核构建中，在四节点 NUMA 配置后加 `--config configs/kunpeng-coherence.toml --set numa.cpu_to_node=0,2`，再把核心放到 `0,0` 做对照。查看 `phase.simulation.roi.coherence` 的所有权转移、失效确认和跨节点字节数。默认关闭这部分时序。详见[双核示例和统计口径](docs/coherence.md)。

**如何对比本地和远端内存？** 在 `--config configs/kunpeng.toml` 后加 `--config configs/kunpeng-numa.toml --set numa.memory_policy=fixed --set numa.fixed_node=2`，再把目标节点改成 0 做对照。单核默认在节点 0。两个实验都保留四个独立内存控制器，只有请求离开共享 LLC 才进入 NUMA 模型。详见[实测数据和适用范围](docs/numa.md)。

| 想了解或修改的部分 | 从这里读代码 |
| --- | --- |
| 命令行、配置覆盖、预热与统计阶段 | [main.cc](src/main.cc) · [runtime_config.cc](src/runtime_config.cc) · [champsim.cc](src/champsim.cc) |
| 处理器、缓存和内存如何连接 | [static_environment.cc](src/static_environment.cc) · [defs.h](inc/defs.h) |
| trace 记录布局、读取和内部指令表示 | [trace_instruction.h](inc/trace_instruction.h) · [tracereader.cc](src/tracereader.cc) · [instruction.h](inc/instruction.h) |
| 乱序流水线、寄存器分配和 ARM64 执行资源 | [ooo_cpu.cc](src/ooo_cpu.cc) · [register_allocator.cc](src/register_allocator.cc) · [aarch64_execution.h](inc/aarch64_execution.h) |
| 缓存、虚拟内存和页表遍历 | [cache.cc](src/cache.cc) · [vmem.cc](src/vmem.cc) · [ptw.cc](src/ptw.cc) |
| 内存后端和结果输出 | [memory_backend.cc](src/memory_backend.cc) · [dram_controller.cc](src/dram_controller.cc) · [toml_printer.cc](src/toml_printer.cc) |

<a id="experiments"></a>
<a id="configuration"></a>

## 4. 修改配置与批量实验

### 哪些改动需要重新编译？

| 改动 | 操作 |
| --- | --- |
| 改 ROB 大小、流水线宽度、缓存组数或访问延迟 | 修改 TOML 或使用 `--set`，直接重新运行 |
| 切换已经编译的预测器、预取器或替换策略 | 在运行时按模块目录名选择 |
| 修改现有模块的 C++ 实现 | 重新执行 `make -j4` |
| 新增、删除、重命名模块，或切换分支后模块集合有变化 | 重新执行 `python3 config.sh` 和 `make -j4` |
| 改核心数、页大小、缓存行大小或组件连接 | 调整编译参数或源码后重新构建 |

`--config` 与 `--set` 都可以多次使用，按照命令行顺序生效，同名参数以后一次为准。没有组件使用的参数会在启动时报错。下面利用第 1 节的测试数据，只改变 ROB 容量，并复用原实验的机器配置。

```bash
bin/champsim --config "$out/run.toml" --set ooo_cpu.cpu0.rob_size=512 \
  --trace-version 2 --no-repeat -w 1000 -i 10000 \
  --toml "$out/rob512.toml" -- "$out/demo.v2"

# 查看指定配置实际生效的参数和可选模块
bin/champsim --config configs/arm64.toml --knobs > "$out/arm64-knobs.toml"
```

| 模块 | 选择参数 | 默认值 |
| --- | --- | --- |
| [分支方向预测](branch/) | `ooo_cpu.cpu0.branch_predictor` | `hashed_perceptron` |
| [分支目标预测](btb/) | `ooo_cpu.cpu0.btb` | `basic_btb` |
| [预取策略](prefetcher/) | `cache.cpu0_l1d.prefetcher` | `no` |
| [缓存替换策略](replacement/) | `cache.cpu0_l1d.replacement` | `lru` |

[配置说明](configs/README.md) 收录了[带注释的示例](configs/sample.toml)、[旧版基线](configs/champsim_config.toml)和 [Lion Cove 配置](configs/lnc.toml)。复现旧实验时注意，旧版基线显式选择了 `bimodal`，与当前默认方向预测器不同。

例如，想试用下一行预取器，可以在原命令的 `--` 前加上 `--set cache.cpu0_l1d.prefetcher=next_line`。要实现自己的策略，可参考 [next_line](prefetcher/next_line/) 和[模块接口](inc/modules.h)，在 `prefetcher/` 下新建目录，保持类名与目录名一致，然后重新发现模块并编译。

### 用 AutoChamp 做对照实验

下面使用第 2 节的 ARM64 变量 `trace`，需要至少 110,000 条有效记录。计划为每种配置预热 10,000 条、测量 100,000 条，分别比较基线、合成物理地址、关闭访存排序停顿和通用执行时序。

```bash
batch=$(mktemp -d)
python3 tools/autochamp/autochamp.py run tools/autochamp/arm64.toml \
  "$trace" -j 2 -o "$batch/results"
head -n 5 "$batch/results/summary.csv"
```

每个实验保存独立的日志和 TOML 统计。普通实验查看 `summary.csv`，分段实验另看 `weighted.csv`。对同一负载的多个 SimPoint 样本，先按指令权重加权 CPI，再取倒数得到 IPC。详见 [AutoChamp 使用说明](tools/autochamp/README.md)。

<details>
<summary>双核与大页构建示例</summary>

以下两条命令分别构建双核默认页版本和单核 16 KiB 页版本。每次普通 `make` 都会把 `bin/champsim` 指向本次构建结果。

```bash
make -j4 CPPFLAGS=-DCHAMPSIM_CORE_COUNT=2
make -j4 CPPFLAGS=-DCHAMPSIM_PAGE_SIZE=16384
```

双核运行需要依次提供两个输入文件，并单独设置 `ooo_cpu.cpu1` 的参数。16 KiB 页要配合 `vmem.pte_page_size=16384`，64 KiB 页使用 `CHAMPSIM_PAGE_SIZE=65536` 并匹配页表层级。参见[双核原子操作示例](tracer/qemu/converter/tests/atomics/README.md)和[不同页大小的验证方法](docs/kunpeng.md#page-size-and-long-runs)。完成后执行 `make -j4` 恢复默认构建。

</details>

<details>
<summary>启用 Ramulator 2 内存后端</summary>

默认使用内置的 `legacy` DRAM 模型。使用 Ramulator 2 时，先按[构建手册](docs/ramulator-integration/ramulator2-reference.md)准备固定版本源码和依赖，再从仓库根目录构建。以下示例假设源码位于相邻的 `ramulator2` 目录。

```bash
make -j4 WITH_RAMULATOR2=1 RAMULATOR2_ROOT="$(realpath ../ramulator2)"
bin/champsim --config configs/lnc.toml --config configs/ramulator2.toml --knobs
```

编译支持和运行时选择是两个步骤。仅启用编译选项仍默认使用 `legacy`。原生后端由 YAML 描述内存器件，不能混用 `pmem.*` 参数。详见[内存模型设计与验证](docs/ramulator-integration/README.md)。

</details>

<a id="results"></a>

## 5. 如何读懂结果

`-w` 和 `-i` 都按每核**退休指令数**计量。指定 `-i` 并省略 `-w` 时，默认预热量为测量指令数的 20%。指定 `-i` 后，普通输入文件默认可循环读取。希望严格执行一次时加 `--no-repeat`，记录不足会报错。

`--toml 文件名` 在运行成功后写出统计数据。`--` 将选项与 trace 路径分开。做精确比较时，从原始计数计算比率，避免展示值的舍入误差。下表以单核为例，MPKI 表示每千条退休指令发生的事件数。

| 要回答的问题 | TOML 中的字段 |
| --- | --- |
| 用的是什么配置？ | `[meta]` 保存命令行和 trace 版本，`[config]` 保存生效参数 |
| 是否重复读取了 trace？ | `meta.trace_reopens.cpu0` 表示 CPU 0 输入文件重新打开的次数 |
| 每周期退休多少条指令？ | `phase.simulation.roi.core.cpu0` 下的 `instructions / cycles`，即 IPC |
| 每千条指令有几次分支预测错误？ | 同一核心下的 `mpki`，只统计分支预测错误 |
| L1D 每千条指令有几次读缺失？ | `phase.simulation.roi.cache.cpu0_l1d.cpu0.load_miss × 1000 / instructions` |
| ARM64 记录是否完整？ | 在核心的 `aarch64` 表检查 `opcode_records`、`user`、`kernel`、`unresolved_branches`、`physical_fragments` 和 `fallback_fragments` |
| 访存去了哪个节点？ | 在 `phase.simulation.roi.numa` 下看 `local_requests`、`remote_requests` 和 `node0.to_node2` 等分路径统计 |

统计文件可以作为下一次运行的 `--config` 输入，但还需指定相同的 trace、格式版本、预热量和测量窗口。比较两个配置时，先核对这些条件，再看 IPC 变化。

<a id="development"></a>

## 6. 开发与测试

```bash
make test      # C++ 模拟器回归
make pytest    # Python 构建、配置与命令行回归
```

修改 ARM64 相关代码时，在安装对应工具依赖后运行下列检查。完整步骤见 [dev 分支 CI](.github/workflows/arm64.yml) 和 [最近的运行记录](https://github.com/Zhen-Su/ChampSim2/actions/workflows/arm64.yml?query=branch%3Adev)。

```bash
make -C tracer/qemu test
python3 -m unittest discover -s tracer/qemu/scripts/tests
python3 -m unittest discover -s tools/autochamp
python3 -m unittest discover -s tools/arm64-experiments
make -C tools/arm64-calibration test
```

### 常见问题

| 现象 | 优先检查 |
| --- | --- |
| 报错 `expected … trace(s)` | 核心数与输入文件数是否相同，是否用 `--` 分隔了 trace 路径 |
| 新增模块后无法选择 | 重新运行 `python3 config.sh` 和 `make`，用 `--knobs` 确认模块名称 |
| 短 trace 无法完成指定窗口 | 对照转换清单检查 `-w + -i`。完整回放可用 `--no-repeat -w 0` 并省略 `-i` |
| 启动时显示 `Simulation Instructions: 9223372036854775807` | 省略 `-i` 时显示的是内部上限。模拟器读到文件末尾后结束，实际指令数以最终报告为准 |
| ARM64 统计缺失或异常 | 确认输入是转换后的 v2，启用了正确配置，并检查转换日志的解码失败数 |

### 更多资料

- [ARM64 完整指南](docs/arm64.md) · [地址翻译与多核共享](docs/arm64-trace-sharing.md) · [鲲鹏实验复现](docs/kunpeng.md)
- [Intel Pin 采集器](tracer/pin/README.md) · [CVP 转换器](tracer/cvp_converter/README.md) · [性能分析工具](tools/perf/README.md)
- [已知问题](BUGS.md) · [贡献指南](CONTRIBUTING.md) · [提交问题](https://github.com/Zhen-Su/ChampSim2/issues)

<details>
<summary>获取上游 SPEC CPU 2026 样本</summary>

上游提供 [trace 文件清单](https://traces.rbera.com/champsim2/spec26/manifest.txt)。可先下载单个 v2 样本，按清单中的 SHA-256 校验后再运行。以下示例使用 SQLite 的第一个切片。

```bash
base=https://traces.rbera.com/champsim2/spec26
sample=708.sqlite_r.sp0.champsim2.zst
data=$(mktemp -d)
curl -fL "$base/$sample" -o "$data/$sample"
sha256sum "$data/$sample"
```

```bash
bin/champsim --trace-version 2 --no-repeat -w 50000000 -i 200000000 \
  --toml "$data/sqlite.toml" -- "$data/$sample"
```

一个负载可能有多个切片。权重见同一数据源下的 `simpoints/<workload>.simpoints.json`。先对保留切片按 `weight / kept_weight` 归一化，再按负载分别汇总。使用 AutoChamp 时请按[权重文件格式](tools/autochamp/README.md#combine-segments-and-simpoint-samples)整理输入。

</details>

## 许可与引用

本项目使用 [Apache License 2.0](LICENSE)。研究中使用 ChampSim 时，请参考 [CITATION.cff](CITATION.cff) 引用原论文。

> Gober, N., Chacon, G., Wang, L., Gratz, P. V., Jimenez, D. A., Teran, E., Pugsley, S., & Kim, J. (2022).
> [The Championship Simulator: Architectural Simulation for Education and Competition](https://doi.org/10.48550/arXiv.2210.14324).

相关研究可收录到 [PUBLICATIONS_USING_CHAMPSIM.bib](PUBLICATIONS_USING_CHAMPSIM.bib)。
