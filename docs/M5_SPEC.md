# Milestone 5 Specification (`docs/M5_SPEC.md`)

> Scope: Lightweight cumulative engine telemetry (`DB::GetStats()`), YCSB-style benchmark driver (`tools/lsm_bench.cc`), reproducible ablation suite (`scripts/run_benchmarks.sh`), raw CSVs & results report (`docs/benchmarks/RESULTS.md`), flagship `README.md`, and GitHub Actions CI workflow (`.github/workflows/ci.yml`).
> All code follows `.agent/rules/lsm-engine.md` (C++20, `-Wall -Wextra -Wpedantic -Werror`, explicit little-endian encoding, strict POSIX durability, explicit `Status` returns).

---

## 1. Telemetry Counters (`DB::GetStats()`)

Existing `DB::GetLevelStats()` and `DBStats` remain unchanged. A new `EngineStats` struct returned by `DB::GetStats()` adds cumulative, monotonically non-decreasing `std::atomic<uint64_t>` counters plus exact storage footprint metrics:

| Field | Definition |
|---|---|
| `levels` | Per-level `(level, file_count, total_bytes)` snapshot from `current_version` |
| `flush_count` | Cumulative MemTable flushes committed to `MANIFEST` |
| `compaction_count` | Cumulative leveled compactions committed to `MANIFEST` |
| `user_bytes_written` | Sum of `key.size() + value.size()` for accepted `Put` / `Delete` operations |
| `wal_bytes_written` | Exact framed WAL bytes written (`25 + key.size() + value.size()` per appended record) |
| `flush_bytes_written` | Exact bytes written to flushed L0 SSTables (`SSTableBuilder::file_size()`) |
| `compaction_bytes_read` | Sum of input SSTable `file_size` bytes fed into committed compactions |
| `compaction_bytes_written` | Exact bytes written to output SSTables by committed compactions |
| `bloom_checks` | Cumulative Bloom filter probes across live **and** retired SSTable readers |
| `bloom_negatives` | Cumulative Bloom filter definite-absent rejections across live **and** retired readers |
| `data_block_reads` | Cumulative SSTable data-block `pread()` calls across live **and** retired readers |
| `on_disk_sst_bytes` | Sum of `total_bytes` across all live SSTables in `current_version` |
| `total_dir_bytes` | Sum of regular file sizes currently inside `db_dir` (WAL + SSTables + MANIFEST + CURRENT) |

### Retired-Reader Monotonicity
Each `DB::Impl` owns a `std::shared_ptr<SSTableIOStats>` sink attached to every `SSTableReader` before that reader is published into a `Version` (on `DB::Open()`, `ExecuteFlush()`, and `ExecuteCompactionJob()`). Readers increment both their per-table counters and the shared sink via `fetch_add(1, std::memory_order_relaxed)`, guaranteeing zero lost counts, zero double-counting, and strict monotonicity even when compactions retire SSTables while snapshot iterators remain open.

---

## 2. Amplification & Read I/O Formulas

For a benchmark run issuing mutations with `user_bytes_written > 0` and tracking exact `live_logical_kv_bytes` (sum of `key.size() + value.size()` across live keys in the benchmark driver):

- **Total Write Amplification (`total_wa`):**
  $$\text{total\_wa} = \frac{\text{wal\_bytes\_written} + \text{flush\_bytes\_written} + \text{compaction\_bytes\_written}}{\text{user\_bytes\_written}}$$
- **SSTable Write Amplification (`sst_wa`):**
  $$\text{sst\_wa} = \frac{\text{flush\_bytes\_written} + \text{compaction\_bytes\_written}}{\text{user\_bytes\_written}}$$
- **Space Amplification (`sa`):**
  $$\text{sa} = \frac{\text{on\_disk\_sst\_bytes}}{\text{live\_logical\_kv\_bytes}}$$
- **Directory Space Amplification (`dir_sa`):**
  $$\text{dir\_sa} = \frac{\text{total\_dir\_bytes}}{\text{live\_logical\_kv\_bytes}}$$
- **Bloom Skip Rate (`bloom_skip_pct`):**
  $$\text{bloom\_skip\_pct} = 100 \times \frac{\text{bloom\_negatives}}{\text{bloom\_checks}}$$
- **Data Block Reads per Op (`block_reads_per_op`):**
  $$\text{block\_reads\_per\_op} = \frac{\text{data\_block\_reads}}{\text{ops}}$$
- **Bloom I/O Reduction (Suite B):**
  $$\text{io\_reduction\_pct} = 100 \times \left(1 - \frac{\text{block\_reads\_per\_op}_{\text{bloom}}}{\text{block\_reads\_per\_op}_{\text{no\_bloom}}}\right)$$

Note on mixed workloads: `lsm_bench` snapshots `EngineStats` before and after the timed workload phase (when measuring reads/mixed workloads on a preloaded database) so `bloom_checks`, `bloom_negatives`, `data_block_reads`, and `WA` deltas reflect the measured phase cleanly, while `sa` and `dir_sa` reflect the final on-disk database footprint.

---

## 3. Workloads & Distributions (`tools/lsm_bench.cc`)

- **Key format:** zero-padded 16-byte decimal keys (`k000000000000000` with suffix `'0'` for live keys, suffix `'1'` for interleaved absent keys) for deterministic ordering and prefix-friendly scanning.
- **Value format:** deterministic seeded pseudo-random bytes of `--value-size` bytes (default `256`).
- **Distributions:**
  - `uniform`: uniform over `[0, num_keys)`.
  - `zipfian`: fast deterministic seeded Gray et al. Zipfian generator (`--zipf-theta`, default `0.99`).
- **Workloads:**
  - `load_seq`: sequential `Put` of keys `[0, num_keys)`.
  - `load_rand`: randomly shuffled/sampled `Put` of `ops` keys over `[0, num_keys)`.
  - `write_heavy`: `80%` `Put` / `20%` `Get` (preloads `num_keys` before timing).
  - `balanced`: `50%` `Put` / `50%` `Get` (preloads `num_keys` before timing).
  - `read_heavy`: `5%` `Put` / `95%` `Get` (preloads `num_keys` before timing).
  - `scan_heavy`: `95%` bounded 50-key `NewIterator` scan / `5%` `Put` (preloads `num_keys` before timing).
  - `negative_lookup`: `100%` `Get` for interleaved absent keys (`k000000000000001`, suffix `'1'`, inside live SSTable bounds; preloads `num_keys` before timing).
- **Latency percentiles:** per-operation latency recorded with `std::chrono::steady_clock` (nanoseconds converted to microseconds), sorted post-run to compute exact `p50_us`, `p95_us`, `p99_us`, and `p999_us`.

---

## 4. Reproducible Ablation Matrix (`scripts/run_benchmarks.sh`)

All runs execute against the `release` build on `/tmp` (native ext4 inside WSL2) and write CSV artifacts + host metadata (`lscpu`, RAM, kernel, `g++ --version`, `df -T /tmp`) under `docs/benchmarks/`:

1. **Suite A — YCSB Workloads** (`bloom_bits=10`, `sync=none`, `memtable_kb=512`, `l0_trigger=4`):
   - `load_seq`, `load_rand`, `write_heavy` (uniform), `balanced` (uniform & zipfian), `read_heavy` (uniform & zipfian), `scan_heavy` (uniform), `negative_lookup` (uniform).
   - Sized (`num_keys=50000`, `l1_max_bytes=2 MiB`, `level_size_multiplier=4`, `max_sstable_bytes=512 KiB`) so SSTables populate `L0`–`L2`.
2. **Suite B — Bloom Filter Ablation** (`negative_lookup` and `read_heavy` uniform):
   - `bloom_bits = 0` vs `10` vs `14`.
3. **Suite C — Durability / Sync Mode Ablation** (`load_rand`):
   - `kNone` (1 thread), `kGroupCommit` (8 threads), `kSync` (1 thread, scaled op count for reasonable ext4 runtime).
4. **Suite D — Leveled Compaction Trigger Ablation** (`load_rand` + `read_heavy`):
   - `l0_trigger = 2` vs `4` vs `8`, comparing `sst_wa`, `total_wa`, `sa`, `read_heavy` `p99_us`, and `num_compactions`.

---

## 5. Verification Gates

1. `tests/metrics_test.cc` passes under both `asan-ubsan` and `tsan`, verifying monotonic non-decreasing counters across flushes and compactions.
2. `LsmBenchSmoke` passes under `asan-ubsan` (zero leaks/UB).
3. Full `asan-ubsan` and `tsan` (`setarch x86_64 -R`) `ctest` suites pass cleanly.
4. `scripts/run_benchmarks.sh` completes and populates `docs/benchmarks/*.csv` and `docs/benchmarks/RESULTS.md` with verbatim measured numbers.
