# 缓存初始驻留与持续竞争

做重复访问实验时，先区分两个时间点。**初始驻留**决定预热结束时哪些缓存行能带入计时区间（ROI）。**持续竞争**决定 ROI 内外部活动以多快的频率驱逐共享末级缓存（LLC）中的干净行。两项可独立启用。默认完整保留预热结果，关闭背景竞争。

## 用同一工作集做三组对照

按[编译说明](../README.md#quickstart)准备默认单核版本，在仓库根目录用 Bash 和 Python 3.11+ 执行。示例把同一份合成 v2 指令流拼接两次，第一遍预热，第二遍计时。三次运行都关闭 trace 自动重读，并使用相同的页分配方式。参数仅供检查机制，未按鲲鹏实测值校准。

```bash
set -e
out=$(mktemp -d)
python3 test/ramulator2/generate_trace.py --instructions 8192 --output "$out/pass.v2"
cat "$out/pass.v2" "$out/pass.v2" > "$out/two.v2"

run_case() {
  local name=$1
  shift
  bin/champsim --trace-version 2 --no-repeat -w 8192 -i 8192 \
    --set vmem.randomization=false "$@" \
    --toml "$out/$name.toml" -- "$out/two.v2"
}

partial=(--set sim.warmup_policy=set_lru --set sim.warmup_seed=17
         --set sim.warmup_retention_pct=60 --set sim.warmup_pte_retention_pct=100)
run_case full
run_case partial "${partial[@]}"
run_case pressure "${partial[@]}" --set cache.llc.background_interval_cycles=32 \
  --set cache.llc.background_seed=73

python3 - "$out" <<'PY'
import sys, tomllib
from pathlib import Path
print("case cycles load_miss translation_miss attempts evictions")
for name in ("full", "partial", "pressure"):
    doc = tomllib.loads((Path(sys.argv[1]) / f"{name}.toml").read_text())
    roi = doc["phase"]["simulation"]["roi"]
    llc = roi["cache"]["llc"]
    attempts, evictions = llc["background_attempts"], llc["background_evictions"]
    assert 0 <= evictions <= attempts
    assert (attempts > 0) == (name == "pressure")
    print(name, roi["core"]["cpu0"]["cycles"], llc["cpu0"]["load_miss"],
          llc["cpu0"]["translation_miss"], attempts, evictions)
PY
```

比较 `full` 与 `partial` 可观察丢失部分预热状态的代价。比较 `partial` 与 `pressure` 可观察计时期间继续驱逐的影响。两个计数器位于 `[phase.simulation.roi.cache.llc]`，分别记录采样次数和真正失效的行数。它们是 LLC 总数，按核的未命中计数在其下的 `cpu0`、`cpu1` 等表内。一次驱逐后若该块没有再次访问，或仍命中私有缓存，LLC 未命中数可能不变。

## 配置与覆盖顺序

| 运行时键 | 默认值 | 生效范围 |
|---|---|---|
| `sim.warmup_retention_pct` | `100` | 全局保留率，整数 0 到 100 |
| `sim.cpu0.warmup_retention_pct` | 继承全局值 | CPU 0 的非页表行。其他核按编号替换 `cpu0` |
| `sim.warmup_pte_retention_pct` | 继承全局值 | 所有核在普通缓存中的页表项（PTE）行 |
| `sim.warmup_policy` | `"hash"` | 可选 `"hash"`、`"recent"` 或 `"set_lru"` |
| `sim.warmup_keep_recent` | `false` | 旧接口，设为 `true` 时选择 `recent` |
| `sim.warmup_seed` | `0` | 非负整数，仅决定 `set_lru` 下的非整数名额如何取整 |
| `cache.llc.background_interval_cycles` | `0` | 0 关闭，正整数表示相邻采样相隔的 LLC 时钟周期数 |
| `cache.llc.background_seed` | `0` | 非负整数，决定计时期间的槽位采样顺序 |

1. **同一个键**按命令行中 `--config` 和 `--set` 的出现顺序覆盖，最后一次写入生效。用旧运行的统计 TOML 作配置时，程序读取其中的 `[config]`，已记录的逐核值和 PTE 值都算显式配置。
2. **不同键**按行的用途选择。PTE 使用页表比例。其余行优先使用归属核的比例，缺省时继承全局值。例如全局 70、CPU 0 为 40、PTE 为 100，则 CPU 0 的普通行按 40% 筛选，未单独配置的 CPU 1 按 70%，两核页表行都保留。后来只改全局值不会消除已指定的逐核值。
3. **兼容旧配置**时，`warmup_keep_recent=true` 和显式 `hash` 或 `set_lru` 会报冲突。切换时同时传 `--set sim.warmup_keep_recent=false --set sim.warmup_policy=set_lru`。显式 `recent` 会使最终配置中的旧开关显示为 `true`。
4. [并行评估脚本](../tools/arm64-experiments/parallel/evaluate.py)会先生成探针估计，再传用户覆盖项。用户显式传入全局保留率时，脚本会清除自动估计的逐核保留率，保留显式逐核值。核对实际输入请查看输出的 `[config.sim]`、各 `[config.sim.cpuN]` 和 `[config.cache.llc]`。

## 预热结束时怎样筛选

任一保留率小于 100 都要求非零预热长度。手动指定 `-w` 最便于复现。仅指定 `-i` 时默认取其五分之一并向下取整。所有比例均为 100 时跳过筛选。背景竞争本身可以配合 `-w 0` 使用。

| 策略 | 普通干净行的选择方式 | 共享副本 |
|---|---|---|
| `hash` | 物理块号映射到 0 至 99，桶号小于保留率时保留 | 各级独立判断，比例相同的同一块得到相同结果 |
| `recent` | 在每个缓存内按请求核分组，优先保留最近访问的行，保留数四舍五入 | 各级各自排序，结果可能不同 |
| `set_lru` | 在同一缓存组内按请求核分组，优先保留最近访问的物理块 | 每个物理块只做一次决定，应用于所有参与筛选的副本 |

`set_lru` 先汇总各级有效副本。任一副本为脏行就保留整块。任一副本标为 PTE 时，干净块按独立的 PTE 比例和物理块哈希筛选。其余块优先采用 LLC 副本所在的组和记录的填入核。若仅私有缓存持有该块，则先选总槽位较多的缓存，容量相同时按缓存名升序。最近访问时刻取所有副本预热命中或填入时间的最大值，同一时刻按物理块号降序决定顺序。丢弃已登记的私有副本时同步更新[一致性目录](coherence.md)。

例如同一核在某组有 5 个候选块，保留率为 50%，先保留最近的 2 个，再按组号和种子决定是否保留第 3 个。同组各核共用这个取整样本，所以两个核各有 1 个候选块且都保留 50% 时，可能同时保留或同时丢弃。比例是多组上的期望值，无法保证每组恰好剩下一半的路。它也不会更改 ROI 内正常的缓存替换算法。

## 持续竞争怎样计时

从每个计时阶段的第一拍开始累计 LLC 时钟，第 N 拍在查询和填入之前选取一个组和路。采样覆盖整个 LLC，包含空槽，命中空槽或脏行时跳过且不重试。有效干净行会失效，尚未使用的本级预取行同时记入 `prefetch.useless`。预热阶段和 `cache.llc.perfect=true` 时暂停采样。每次开始新阶段都重置间隔计数和采样序号。

- 采样对各槽位等概率，热行也可能被选中。被驱逐的槽位可立即重用。模型不保留外部占用者，不生成额外访存、写回或互连请求。
- LLC 允许私有缓存持有 LLC 中不存在的块。计时驱逐只影响 LLC 本身，私有副本、目录和已发出的请求继续有效。需要严格包含关系的机器需另建反向失效模型。
- 页表保留率只在预热结束时起作用。ROI 内有效且干净的 LLC 页表行仍可能被驱逐。PTE 标记来自填入时的翻译请求，调节该比例不会清空 TLB 或页表遍历器内部缓存。固定时延页表遍历不产生逐级 PTE 读请求。
- 预热筛选只检查切换时已经驻留的行，包括普通缓存中的指令行。未完成的请求可能在 ROI 内填入。脏行、TLB 和完美缓存跳过筛选。因此 0% 保留率也不能复现完整冷启动。单核预置的 `cache.cpu0_l2c.prime_lines` 在初始化时以脏行填入，仍为脏行时同样受到保护。

用真实 trace 校准时，先对齐准备过程、计时窗口、物理地址布局和 CPU 绑核，再分别检查缓存未命中、[NUMA 请求分布](numa.md)及周期数。固定一组种子便于回归，多组种子可用于估计采样波动。不要把示例中的驱逐间隔直接当作目标硬件的竞争强度。

## 检查模拟器的实际驻留情况

查看 TOML 的 `phase.simulation.roi.cache.llc.occupancy` 或 JSON 中对应阶段的 `roi.LLC.occupancy`。用 `start_valid_lines` 或 `end_valid_lines` 除以 `capacity_lines`，可得到模拟 LLC 在计时开始或结束时的占用率。起点在预热筛选之后，终点以最后一个核完成该阶段时的状态为准。两个快照无法给出期间的平均或峰值占用率。

`start_dirty_lines`、`end_dirty_lines` 统计有效脏行，`start_pte_lines`、`end_pte_lines` 统计有效页表行。两者可能重叠，均已包含在有效行总数内。真机共享缓存域和本批工作集的估计方法见[鲲鹏观测报告](kunpeng-adaptive/README.md)。
