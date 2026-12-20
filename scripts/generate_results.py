#!/usr/bin/env python3
"""Generate docs/benchmarks/RESULTS.md verbatim from benchmark CSV files."""

import csv
import pathlib
import sys


def load_csv(path: pathlib.Path) -> list[dict[str, str]]:
    with path.open("r", newline="", encoding="utf-8") as f:
        return list(csv.DictReader(f))


def fmt_float(val: str, digits: int = 2) -> str:
    return f"{float(val):.{digits}f}"


def fmt_int(val: str) -> str:
    return f"{int(val):,}"


def main() -> int:
    out_dir = pathlib.Path(sys.argv[1])
    host_info = (out_dir / "host_info.txt").read_text(encoding="utf-8").strip()

    suite_a = load_csv(out_dir / "suite_a_ycsb.csv")
    suite_b = load_csv(out_dir / "suite_b_bloom.csv")
    suite_c = load_csv(out_dir / "suite_c_sync.csv")
    suite_d = load_csv(out_dir / "suite_d_l0_trigger.csv")

    lines: list[str] = [
        "# Milestone 5 Benchmark & Ablation Results",
        "",
        "All measurements were produced verbatim by `scripts/run_benchmarks.sh` against the `release` (`-O3 -DNDEBUG`) build on native ext4 inside WSL2 (`/tmp`). WSL2 virtualizes storage barriers and page-cache flush latency over the Windows host disk; absolute `fsync()` throughput differs from bare-metal NVMe with `O_DIRECT`, while relative amplification and Bloom I/O trends reflect engine mechanics directly.",
        "",
        "## Host Environment",
        "",
        "```text",
        host_info,
        "```",
        "",
        "## Suite A — YCSB Workloads (`bloom=10`, `sync=none`, `memtable=512 KiB`, `l0_trigger=4`, `num_keys=50,000`, `value_size=256 B`)",
        "",
        "| Label | Dist | Ops | Ops/sec | p50 (µs) | p95 (µs) | p99 (µs) | p99.9 (µs) | Total WA | SST WA | SA | Dir SA | Block Reads/op | Max Level | Flushes | Compactions |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|---:|",
    ]
    for r in suite_a:
        lines.append(
            f"| `{r['label']}` | {r['dist']} | {fmt_int(r['ops'])} | {fmt_float(r['ops_per_sec'], 1)} "
            f"| {fmt_float(r['p50_us'])} | {fmt_float(r['p95_us'])} | {fmt_float(r['p99_us'])} | {fmt_float(r['p999_us'])} "
            f"| {fmt_float(r['total_wa'], 3)} | {fmt_float(r['sst_wa'], 3)} | {fmt_float(r['sa'], 3)} | {fmt_float(r['dir_sa'], 3)} "
            f"| {fmt_float(r['block_reads_per_op'], 4)} | L{r['max_level']} | {r['num_flushes']} | {r['num_compactions']} |"
        )

    # Suite B: compute I/O reduction % and SST overhead vs bloom=0 baseline per workload.
    b_base: dict[str, dict[str, str]] = {}
    for r in suite_b:
        if r["bloom_bits"] == "0":
            b_base[r["workload"]] = r

    lines += [
        "",
        "## Suite B — Bloom Filter Ablation (`num_keys=50,000`, `ops=25,000`, `value_size=256 B`, uniform)",
        "",
        "| Label | Workload | Bloom Bits | Ops/sec | p50 (µs) | p99 (µs) | Bloom Skip % | Block Reads/op | I/O Reduction % | SST Bytes | SST Overhead vs 0 |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for r in suite_b:
        base = b_base[r["workload"]]
        base_io = float(base["block_reads_per_op"])
        cur_io = float(r["block_reads_per_op"])
        io_red = 100.0 * (1.0 - cur_io / base_io) if base_io > 0 else 0.0
        base_sz = int(base["sst_bytes"])
        cur_sz = int(r["sst_bytes"])
        overhead_pct = 100.0 * (cur_sz - base_sz) / base_sz if base_sz > 0 else 0.0
        lines.append(
            f"| `{r['label']}` | `{r['workload']}` | {r['bloom_bits']} | {fmt_float(r['ops_per_sec'], 1)} "
            f"| {fmt_float(r['p50_us'])} | {fmt_float(r['p99_us'])} | {fmt_float(r['bloom_skip_pct'])}% "
            f"| {fmt_float(r['block_reads_per_op'], 4)} | {io_red:.2f}% | {fmt_int(r['sst_bytes'])} | {overhead_pct:+.2f}% |"
        )

    lines += [
        "",
        "## Suite C — Durability / Sync Mode Ablation (`load_rand`, `num_keys=50,000`, `value_size=256 B`)",
        "",
        "| Label | Sync Mode | Threads | Ops | Ops/sec | p50 (µs) | p95 (µs) | p99 (µs) | p99.9 (µs) | Total WA | SST WA | Elapsed (s) |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for r in suite_c:
        lines.append(
            f"| `{r['label']}` | `{r['sync_mode']}` | {r['threads']} | {fmt_int(r['ops'])} "
            f"| {fmt_float(r['ops_per_sec'], 1)} | {fmt_float(r['p50_us'])} | {fmt_float(r['p95_us'])} "
            f"| {fmt_float(r['p99_us'])} | {fmt_float(r['p999_us'])} | {fmt_float(r['total_wa'], 3)} "
            f"| {fmt_float(r['sst_wa'], 3)} | {fmt_float(r['elapsed_sec'], 3)} |"
        )

    lines += [
        "",
        "## Suite D — Leveled Compaction Trigger Ablation (`l0_trigger = 2, 4, 8`, `num_keys=50,000`, `ops=50,000`, uniform)",
        "",
        "| Label | Workload | L0 Trigger | Ops/sec | p99 (µs) | Total WA | SST WA | SA | Block Reads/op | Max Level | Compactions |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|---|---:|",
    ]
    for r in suite_d:
        lines.append(
            f"| `{r['label']}` | `{r['workload']}` | {r['l0_trigger']} | {fmt_float(r['ops_per_sec'], 1)} "
            f"| {fmt_float(r['p99_us'])} | {fmt_float(r['total_wa'], 3)} | {fmt_float(r['sst_wa'], 3)} "
            f"| {fmt_float(r['sa'], 3)} | {fmt_float(r['block_reads_per_op'], 4)} | L{r['max_level']} | {r['num_compactions']} |"
        )

    lines += [
        "",
        "Raw CSV artifacts: `suite_a_ycsb.csv`, `suite_b_bloom.csv`, `suite_c_sync.csv`, `suite_d_l0_trigger.csv`.",
        "",
    ]

    (out_dir / "RESULTS.md").write_text("\n".join(lines), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
