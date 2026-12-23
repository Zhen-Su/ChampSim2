# 鲲鹏单核 L1D 预取对照

使用一份已校验的 Linux 客体采集结果和同一静态 ELF 的七次原生 PMU 测量，比较关闭预取和四种 L1D 预取策略。每种策略均运行冷启动和一次完整预热。工具保留两组结果，不会根据其中一组误差修改默认配置。

## 准备输入

按[鲲鹏单核校准指南](../../docs/kunpeng.md#reproduce-the-comparison)准备 Python 3.11+、单核 4 KiB 模拟器和独立负载。以下命令从仓库根目录执行，假设 `run` 是存放 `query` 和 `deflate` 的目录。每个采集目录应包含

- `console.log` 中的客体校验和
- `results/manifest.json` 和 `results/trace_vcpu0.champsim2.zst`
- 原生运行输出的 `native.csv`，也可通过 `--native-csv` 指向独立文件

## 扫描预取器

```bash
tool=tools/arm64-experiments
out=$(mktemp -d)
for task in query deflate; do
  python3 "$tool/cache_sweep.py" "$run/$task" -o "$out/$task" || exit 1
done
head -n 4 "$out/query/summary.csv"
```

默认扫描 `no`、`ip_stride`、`next_line`、`va_ampm_lite` 和 `spp_dev`。对每份采集依次执行十次回放，每次默认限时 300 秒。先检查两个候选时可缩小范围。

```bash
python3 "$tool/cache_sweep.py" "$run/query" -o "$out/subset" \
  --binary bin/champsim --timeout 600 \
  --prefetcher no --prefetcher ip_stride
```

每次运行须指定**新的输出目录**。若校验失败，请检查日志后换一个目录重试。工具将 [kunpeng.toml](../../configs/kunpeng.toml) 复制至输出目录的 `configs/`，只添加 `cache.cpu0_l1d.prefetcher`。原配置保持不变。调用 [replay.py](replay.py) 生成 `replay/cold-策略名.toml` 和 `replay/warm-策略名.toml`，保存配套日志与原始对照表。预热使用相同 trace 的两份显式拼接，以第一份预热，第二份测量，禁止自动回卷。

在冷、热两组都通过采集摘要、校验和、指令数、预热长度、trace 重开次数和生效预取器检查后，`summary.csv` 给出一行原生数据和每个候选的冷、热两行。按 `phase` 和 `prefetcher` 分组比较。用另一组独立负载检验观察到的变化能否复现。

## 仅审计已有 TOML

无须重新仿真。一次只审计相同负载、相同预热条件且文件名不同的报告。冷启动省略 `--warm`。

```bash
python3 "$tool/cache_audit.py" "$run/query" "$run/query/native.csv" \
  "$out/query/replay"/warm-*.toml --warm -o "$out/query-warm.csv"
```

| 字段 | 含义 |
|---|---|
| `ipc`、`branch_mpki` | 每周期退休指令数、每千条指令的分支预测错误数 |
| `l1d_read_mpki` | 延续 [compare.py](compare.py) 的口径。原生行为硬件读缺失事件的每千条指令次数中位数，模拟行为全部 `load_miss` 的每千条指令次数 |
| `load_hit`、`load_miss`、`load_miss_merge` | 加载命中、所有加载缺失、其中并入在途请求的加载缺失 |
| `load_miss_unmerged`、`load_fill` | 从加载缺失中扣除合并请求的数量，以及实际完成的加载填充。跨测量窗口或不同请求合并可使两者不同 |
| `prefetch_*`、`prefetch_access_*` | 预取器本身的行为和按 PREFETCH 请求类型统计的缓存访问，分别读取，不能直接相加 |
| `*_mpki`、`*_abs_diff`、`*_error_pct` | 每千条指令的事件数、与硬件值之差的绝对值、带符号的相对百分比误差 |

硬件可选事件缺失时对应硬件指标和差值留空，硬件值为零时仅保留绝对差。原始缺失、扣除合并后的缺失和填充数各自回答不同问题，没有一个指标可以直接认定为等价的硬件 PMU 事件。选择候选时要同时检查 IPC、缺失数、预取流量以及冷、热状态，避免只挑选单项最接近真机的配置。
